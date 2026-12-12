# 方案3 完整实现方案（基于 OpenCTP + eBPF）

## 方案定位

**极轻侵入业务代码 + 内核级时间戳 + 100% 精准匹配**，是生产环境下性价比最高的 T2O 测量方案。

- 代码侵入：仅业务层新增 3~5 行代码，**完全不修改 OpenCTP SDK 源码**
- 时间戳精度：内核网络栈级（与真实硬件 PHY 层误差 < 1μs）
- 匹配精度：单笔订单精准对应到触发它的那笔 Tick，无错配
- 核心原理：利用 CTP 协议的**客户端自定义订单字段**透传行情唯一标识，eBPF 在内核层抓包提取标识并打时间戳，最终做精确匹配计算。

---

## 一、前置准备与基础约定

### 1. 环境依赖

| 类别 | 要求 | 说明 |
| --- | --- | --- |
| 系统 | Linux 5.4+，推荐 5.10+ | 支持 eBPF、BTF、ring buffer |
| 工具链 | clang + llvm + libbpf-dev + bpftool | 编译加载 eBPF 程序 |
| SDK | OpenCTP（任意版本） | 仅使用官方 API，不修改源码 |
| 已知信息 | 行情前置 IP:Port、交易前置 IP:Port | 用于 eBPF 过滤指定连接流量 |

### 2. 核心前提：CTP 字段可透传

CTP 协议中的 `OrderRef`（订单引用号）是**客户端完全自定义字段**，长度为 13 字节（`char[13]`），交易所仅透传、不校验任何内容。我们就是利用这个字段，把触发订单的行情 ID 从业务层透传到网络报文里，供 eBPF 提取匹配。

> 
> OpenCTP 中对应结构体：`CThostFtdcInputOrderField::OrderRef`

### 3. 整体架构

```
交易所行情 → 网卡 → 内核协议栈 → OpenCTP MdApi → 业务策略 → OpenCTP TraderApi → 内核协议栈 → 网卡 → 券商前置
                ↑接收戳                          ↑                          ↓发送戳
              eBPF抓包                     填充行情ID                eBPF抓包
                ↓                                                          ↓
                └────────────── 行情ID-时间映射表 ←── 透传 ─── 订单ID提取 ────┘
                                                                 ↓
                                                           T2O计算 + 百分位统计
```

---

## 二、第一步：业务侧改造（仅 3 步，极轻侵入）

这是全方案唯一需要修改业务代码的地方，**完全不碰 OpenCTP 源码**，只在你自己的策略逻辑里加几行。

### 1. 定义行情唯一标识规则

按**合约维度**维护一个自增序号，每收到一笔 Tick 序号 +1，组合成唯一标识：

```
标识格式：合约代码 + ":" + 6位递增序号
示例：IF2506:001234
```

- 总长度：合约最多 8 字节 + 冒号 1 字节 + 序号 6 字节 = 15 字节以内，刚好适配 `OrderRef` 的 13 字节限制（国内期货合约一般 6 字节，如 IF2506，总长度 6+1+6=13，正好填满）
- 序号范围：6 位数字最多支持 100 万笔 Tick，单日单个合约绰绰有余

### 2. 行情回调中记录当前 Tick ID

在 OpenCTP 行情回调函数 `OnRtnDepthMarketData` 的第一行，更新当前合约的 Tick 序号：

```
// 全局/策略实例内：按合约维护tick序号
std::unordered_map<std::string, uint64_t> tick_seq_map;

void MdSpi::OnRtnDepthMarketData(CThostFtdcDepthMarketDataField *pDepthMarketData)
{
    std::string instrument = pDepthMarketData->InstrumentID;
    uint64_t cur_tick_id = ++tick_seq_map[instrument]; // 本合约tick序号自增
    
    // 【关键】缓存当前这笔tick的ID，供策略下单时使用
    last_tick_id[instrument] = cur_tick_id;
    
    // ---- 以下是你原来的行情处理、订单簿更新、策略逻辑 ----
    // ...
}
```

### 3. 下单时写入 OrderRef 透传标识

在调用 `ReqOrderInsert` 下单前，把触发这笔订单的 Tick ID 格式化到 `OrderRef` 字段：

```
int TraderSpi::send_order(const std::string& instrument, double price, int volume, int direction)
{
    CThostFtdcInputOrderField order = {0};
    // ... 填充其他字段：合约、价格、数量、方向等
    
    // 【关键】透传行情ID到OrderRef
    uint64_t tick_id = last_tick_id[instrument];
    snprintf(order.OrderRef, sizeof(order.OrderRef), 
             "%s:%06lu", instrument.c_str(), tick_id);
    
    return api->ReqOrderInsert(&order, request_id++);
}
```

> 
> 至此业务侧改造完成，总共新增不到 10 行代码，完全不影响原有逻辑。

---

## 三、第二步：eBPF 内核态实现（零侵入业务）

eBPF 程序运行在内核态，负责在网络栈入口/出口打时间戳、提取报文数据、传递给用户态。

### 1. 挂载点选择（精度最优）

选择最接近物理网卡的 tracepoint，时间戳精度远高于 socket 层：

- **行情接收侧**：`tracepoint:net:netif_rx`
网卡硬件中断后、进入内核协议栈前的入口，时间最接近真实接收时刻
- **订单发送侧**：`tracepoint:net:net_dev_queue`
内核协议栈处理完成、交给网卡硬件发送前的出口，时间最接近真实发送时刻

### 2. 核心过滤逻辑

通过五元组（源IP、目的IP、源端口、目的端口、协议）过滤，只保留目标流量：

- 入站报文：源 IP = 行情前置 IP，源端口 = 行情前置端口 → 行情报文
- 出站报文：目的 IP = 交易前置 IP，目的端口 = 交易前置端口 → 订单报文

### 3. 数据提取与上报

内核态不做复杂协议解析，只提取必要元数据，通过 **BPF ring buffer** 传给用户态：

```
// 上报给用户态的统一数据结构
struct event {
    uint64_t timestamp_ns;  // 内核时间戳（纳秒）
    uint8_t  direction;     // 0=行情接收，1=订单发送
    uint32_t payload_len;   // 报文payload长度
    char     payload[128];  // payload前128字节（足够包含OrderRef）
};
```

### 4. 内核态代码框架（简化版）

```
#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include <linux/netdevice.h>

struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 1 << 20); // 2MB环形缓冲区
} rb SEC(".maps");

// 行情前置IP:port（编译期或用户态注入）
#define MD_IP   0x01020304  // 1.2.3.4 大端序
#define MD_PORT 12345
// 交易前置IP:port
#define TD_IP   0x05060708  // 5.6.7.8
#define TD_PORT 54321

SEC("tracepoint/net/netif_rx")
int on_netif_rx(struct trace_event_raw_netif_rx *ctx)
{
    // 解析IP头、TCP头，过滤行情前置的入站流量
    // ... 五元组匹配逻辑
    
    struct event *e = bpf_ringbuf_reserve(&rb, sizeof(*e), 0);
    if (!e) return 0;
    
    e->direction = 0;
    e->timestamp_ns = bpf_ktime_get_ns(); // 内核纳秒级时间戳
    bpf_probe_read(&e->payload, 128, ctx->data_ptr);
    
    bpf_ringbuf_submit(e, 0);
    return 0;
}

SEC("tracepoint/net/net_dev_queue")
int on_net_dev_queue(struct trace_event_raw_net_dev_queue *ctx)
{
    // 解析IP头、TCP头，过滤发往交易前置的出站流量
    // ... 五元组匹配逻辑
    
    struct event *e = bpf_ringbuf_reserve(&rb, sizeof(*e), 0);
    if (!e) return 0;
    
    e->direction = 1;
    e->timestamp_ns = bpf_ktime_get_ns();
    bpf_probe_read(&e->payload, 128, ctx->data_ptr);
    
    bpf_ringbuf_submit(e, 0);
    return 0;
}

char _license[] SEC("license") = "GPL";
```

---

## 四、第三步：用户态解析与匹配逻辑

用户态程序负责从 ring buffer 读取数据、解析 CTP 协议、匹配行情和订单、计算统计指标。

### 1. 行情侧：构建 Tick ID → 内核时间映射

1. 读取 eBPF 上报的行情报文，解析 FTD 协议头，判断是否为深度行情报文
2. 从报文中提取 `InstrumentID`（合约代码）
3. 按合约 + 接收顺序分配递增 Tick 序号（和业务侧序号完全对齐，因为 TCP 保序）
4. 存入哈希表：`key = 合约 + ":" + 序号`，`value = 内核接收时间戳`

> 
> 序号对齐原理：同一个 TCP 连接上，报文到达内核的顺序和到达用户态的顺序严格一致，因此两边按接收顺序自增的序号 100% 一一对应。

### 2. 订单侧：提取透传的行情 ID

1. 读取 eBPF 上报的订单报文，解析 FTD 协议头，判断是否为下单请求报文
2. 从报文中提取 `OrderRef` 字段
3. 解析 `OrderRef` 字符串，得到合约代码和 Tick 序号，还原出行情 Key

### 3. T2O 计算与统计

```
// 匹配计算
std::string tick_key = parse_order_ref(order_payload);
auto it = tick_time_map.find(tick_key);
if (it != tick_time_map.end()) {
    uint64_t t2o_ns = order_send_time_ns - it->second;
    latency_samples.push_back(t2o_ns);
}

// 统计指标（核心看尾部延迟）
sort(latency_samples.begin(), latency_samples.end());
double p50 = percentile(latency_samples, 0.50);
double p99 = percentile(latency_samples, 0.99);
double p999 = percentile(latency_samples, 0.999);
```

---

## 五、进阶：序号对齐校验（可选）

如果担心极端场景下序号错位，可以用**行情特征校验法**做对齐验证，无需额外改代码：

1. 从行情报文中提取 `LastPrice`（最新价）、`Volume`（成交量）、`OpenInterest`（持仓量）三个字段
2. 业务侧也记录这三个字段，和 Tick ID 绑定
3. 每隔 100 个 Tick 用特征字段做一次交叉校验，确认序号对齐

> 
> 正常 TCP 连接下不会出现错位，该步骤仅用于极端场景的兜底验证。

---

## 六、误差分析与校准

### 1. 误差来源

本方案测量的是「内核网络栈入口 → 内核网络栈出口」的延迟，和真实硬件级 T2O（PHY 进 → PHY 出）的误差来自两部分：

- 接收侧：网卡 PHY → MAC → DMA → netif_rx 挂载点，约 200~500ns
- 发送侧：net_dev_queue 挂载点 → DMA → MAC → PHY，约 200~500ns
- 总误差：约 0.5~1μs，对于微秒级的 T2O 来说完全可接受

### 2. 校准方法

如果需要更接近真实值，可以用一次硬件 TAP 测量做基准，得到固定偏移量，后续所有结果加上该偏移量即可。

---

## 七、方案优势与适用场景

### 优势

1. **精度高**：内核级时间戳，远优于纯软件埋点，接近硬件旁路精度
2. **侵入极低**：仅业务层加几行代码，不碰 SDK，不重启进程也能加载 eBPF
3. **匹配 100% 准确**：通过透传 ID 精准对应，不会出现时间窗口法的错配问题
4. **安全稳定**：eBPF 运行在内核沙箱，崩溃不影响业务进程，可动态加载卸载
5. **可扩展**：可以同时叠加 uprobe 勾 OpenCTP 内部函数，进一步拆分 SDK 解码、编码耗时

### 适用场景

- 生产环境常驻性能监控
- 优化前后的精准对比测试
- 低延迟系统的性能基线建立
- 求职项目中的性能指标实测

---

## 八、关键避坑点

1. **OrderRef 长度不要越界**：CTP 中是 13 字节，格式化时注意控制长度，避免内存越界
2. **TCP 粘包处理**：用户态解析时根据 FTD 协议头的长度字段切分报文，不要按单次上报解析
3. **多合约独立计数**：每个合约维护自己的 Tick 序号，不能全局共用
4. **过滤空报文**：忽略纯 ACK、心跳等零 payload 报文，避免无效统计
5. **预热后再统计**：正式统计前先跑 1000+ 笔 Tick，预热缓存、连接和 eBPF 映射
6. **时间单位统一**：内核时间戳是纳秒，输出时统一转成微秒（μs）便于阅读

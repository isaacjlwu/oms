# 项目二：低延迟订单执行与实时风控系统测试报告

> 测试日期：2026-11-27  
> 状态：实现与自动化验证完成，等待人工验收。  
> 结论仅适用于本报告列明的源码、环境和本地测试范围，不构成真实券商生产环境验证。

## 1. 结论摘要

- 最终工业风控版本在 Release、ASan、UBSan、TSan 下均为 **8/8 通过**，总耗时分别为 10.81、19.81、13.75、34.33 秒。QuickFIX TSan 仍只使用既有的两项上游 suppression，未扩大范围。
- 独立直测结果：`core_tests` 194 项、`recovery_tests` 65 项、`reconcile_tests` 46 项、`openctp_gateway_tests` 107 项均为 0 失败；`journal_tests` 六个分组全部通过。
- 随机模型以固定种子执行两轮，每轮 1,000,000 条命令，共 3,727,560 项检查、0 失败；两轮最终状态哈希均为 **6578663068005765467**，外部新单数均为 50,000，成交数均为 6,593。
- 同步风控在 1,000 笔非交叉卖单和 STP 索引开启的负载下，五轮 P99/P999 中位数为 **486/644 ns**；Memory 命令到确认五轮 P99/P999 中位数为 **9,476/36,893 ns**，均达到对应目标。
- Buffered、Sync 和 QuickFIX 单独测量，不套用内存网关目标。Sync 的五轮 P99/P999 中位数约为 6.526/8.750 ms；QuickFIX 既有本地会话基线的五轮 P99 中位数约 151.596 us。
- schema v2 持久化账户、策略、合约维度额度，显式今/昨仓、期货乘数、保证金、手续费、STP、日成交额、行情时效、kill switch 与对账状态；恢复测试不会自动重发新单或撤单。
- OpenCTP TTS 7×24 最终授权闭环只包含一次旧单撤销和一次新单：旧 `SHFE rb2705` 买开 1 手活动单撤销 1 次；新 `SHFE rb2705` 买开 1 手 IOC 限价单外发 1 次，无撤单、无重试，最终 TradeID `675` 对应柜台 `Filled`、成交 1 手、多头 1、空头 0。详见第 9.7 节。
- 两次在线 mutation 的当次程序都因最终快照校验失败返回 `ok=false`，这些失败原样保留；修复身份匹配和非整元资金转换后，仅以独立只读重启完成交叉核验，没有再次撤单或报单。当前结果仍是回放模拟验收，不是真实券商或生产账务验收。

## 2. 测试环境

| 项目 | 实际环境 |
| --- | --- |
| 系统 | Linux x86_64，内核 `7.0.0-43-generic`，内核标识包含 `24.04.1-Ubuntu` |
| 编译器 | `/usr/bin/c++`，GCC 14.3.0 |
| Release 构建 | `CMAKE_BUILD_TYPE=Release`，`OMS_SANITIZER` 为空 |
| Sanitizer 构建 | `RelWithDebInfo`，分别启用 `address`、`undefined`、`thread` |
| CPU | 11th Gen Intel Core i7-11800H，8 核 16 线程，800 MHz–4.6 GHz |
| 内存 | 31 GiB |
| 临时文件与日志磁盘 | `/tmp` 位于 `/dev/nvme0n1p5`，ext4，`rw,relatime` |
| 时间 | 逻辑时钟用于确定性测试，`steady_clock` 用于性能测试；TTS 回放行情时效使用 `system_clock` 接收时间，不使用旧源时间 |

原始环境输出见 [environment.log](evidence/environment.log)。本机未做 CPU 绑核、隔离核或固定频率，性能数字不应外推到其他机器或生产环境。

## 3. 构建与复现命令

所有构建和测试均从仓库根目录通过 `./shifu` 执行。以下命令中的 `P` 指向项目二目录：

```bash
P=/media/isaac/DATA/quant/study/kungfu/quant-resume-prep/consume_project/project2_oms_risk
set -o pipefail

./shifu exec cmake -S "$P" -B "$P/build/release" -DCMAKE_BUILD_TYPE=Release
./shifu exec cmake --build "$P/build/release" -j2
./shifu exec ctest --test-dir "$P/build/release" --output-on-failure
```

Sanitizer 构建与复验方式：

```bash
./shifu exec cmake -S "$P" -B "$P/build/asan" -DOMS_SANITIZER=address
./shifu exec cmake --build "$P/build/asan" -j2
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
  ./shifu exec ctest --test-dir "$P/build/asan" --output-on-failure

./shifu exec cmake -S "$P" -B "$P/build/ubsan" -DOMS_SANITIZER=undefined
./shifu exec cmake --build "$P/build/ubsan" -j2
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ./shifu exec ctest --test-dir "$P/build/ubsan" --output-on-failure

./shifu exec cmake -S "$P" -B "$P/build/tsan" -DOMS_SANITIZER=thread
./shifu exec cmake --build "$P/build/tsan" -j2
./shifu exec ctest --test-dir "$P/build/tsan" --output-on-failure
```

ASan 在本机需要关闭命令沙箱执行，因为沙箱的 `sbox.so` 会在 libasan 之前预加载；这是执行环境要求，不是测试跳过条件。TSan 的 CTest 属性为 `fix_gateway_tests` 设置 `halt_on_error=1` 和项目内 suppression 文件，详见第 10 节。

### 3.1 最终 Release 独立直测

```bash
./shifu exec "$P/build/release/core_tests" \
  2>&1 | tee "$P/evidence/core_tests_direct.log"
./shifu exec "$P/build/release/journal_tests" \
  2>&1 | tee "$P/evidence/journal_tests_direct.log"
./shifu exec "$P/build/release/recovery_tests" \
  2>&1 | tee "$P/evidence/recovery_tests_direct.log"
./shifu exec "$P/build/release/fix_gateway_tests" \
  2>&1 | tee "$P/evidence/fix_gateway_tests_direct.log"
./shifu exec "$P/build/release/random_model_tests" 1000000 \
  2>&1 | tee "$P/evidence/random_model_tests_direct.log"
```

### 3.2 最终性能复测

```bash
./shifu exec "$P/build/release/oms_benchmark" \
  2>&1 | tee "$P/evidence/benchmark.log"
./shifu exec "$P/build/release/fix_benchmark" \
  2>&1 | tee "$P/evidence/fix_benchmark.log"
```

## 4. Release 与直接测试输出

| 测试 | 最终结果 | 原始证据 |
| --- | --- | --- |
| `core_tests` | 194 checks，0 failures | [industrial_direct_tests.log](evidence/industrial_direct_tests.log) |
| `journal_tests` | 六个分组全部通过；程序未输出断言总数 | [industrial_direct_tests.log](evidence/industrial_direct_tests.log) |
| `recovery_tests` | 65 checks，0 failures | [industrial_direct_tests.log](evidence/industrial_direct_tests.log) |
| `reconcile_tests` | 46 checks，0 failures | [industrial_direct_tests.log](evidence/industrial_direct_tests.log) |
| `fix_gateway_tests` | 87 checks，0 failures | [fix_gateway_tests_direct.log](evidence/fix_gateway_tests_direct.log) |
| `openctp_gateway_tests` | 107 checks，0 failures | [industrial_openctp_direct.log](evidence/industrial_openctp_direct.log) |
| `random_model_tests 1000000` | 3,727,560 checks，0 failures | [industrial_random_model.log](evidence/industrial_random_model.log) |
| `oms_scenario` | CTest 通过 | [industrial_release_ctest.log](evidence/industrial_release_ctest.log) |

最终 Release CTest 八项合计耗时 10.81 秒，0 失败。独立直测用于保留各测试程序自身的检查计数和确定性哈希，不只依赖 CTest 的进程退出码。

## 5. 设计测试矩阵完成情况

| 设计项 | 覆盖结果 | 主要证据 |
| --- | --- | --- |
| 订单状态机 | 覆盖合法/非法迁移、迟到 Accepted、撤单中成交、终态冲突；非法操作不修改业务状态 | `core_tests` |
| 命令与回报幂等 | 覆盖同 ID 同内容重试、同 ID 内容冲突、重复成交/撤单回报、恢复后重试 | `core_tests`、`recovery_tests`、随机模型 |
| 同步风控与账务 | 覆盖字段与合约、价格/数量边界、金额与溢出、频率窗口、资金/仓位预留、部分成交与释放 | `core_tests`、随机模型 |
| 乱序与故障注入 | 覆盖模拟网关接受、拒单、部分/全部成交、撤单结果、重复/乱序/延迟/丢弃、断线和核对 | `core_tests`、`recovery_tests` |
| 日志与快照 | 覆盖 CRC32、Payload 往返、空日志、半条尾记录、中段损坏、状态哈希、快照原子替换与校验 | `journal_tests` 六分组 |
| QuickFIX 4.4 | 覆盖 D/F/8/9 业务消息、字段映射、心跳、重连、序列号、PossDup、重发和 GapFill | `fix_gateway_tests` |
| 随机参考模型 | 固定种子双轮运行，对照订单状态、累计成交、现金、预留、成交数和外部订单数 | `random_model_tests` |
| Sanitizer | ASan/UBSan/TSan 回归通过；QuickFIX TSan 例外单独披露 | 第 10 节 |
| OpenCTP TTS 7×24 | 完整风控/OMS/Sync 日志链路；唯一旧单撤销和唯一 IOC 成交，最终只读核验订单、TradeID、持仓与资金方向 | 第 9.7 节 |
| 性能 | 风控、Memory/Buffered/Sync、本地 QuickFIX 分别执行五轮并保留每轮分位数 | 第 8 节 |

## 6. 确定性随机模型

最终独立命令为 `random_model_tests 1000000`，程序内部以种子 `0x5eed1234` 完整运行两次：

| 指标 | 结果 |
| --- | ---: |
| 每轮命令数 | 1,000,000 |
| 完整运行轮数 | 2 |
| 检查数 | 3,727,560 |
| 失败数 | 0 |
| 两轮最终状态哈希 | 6578663068005765467 |
| 每轮外部新单数 | 50,000 |
| 每轮成交数 | 6,593 |
| 非法状态迁移接受数 | 0 |

50,000 个唯一新单只产生 50,000 次外部新单发送，随机重试没有增加外部订单。测试同时断言两轮外部订单数和成交数一致。当前自动断言保存并比较最终状态哈希及计数，未另行导出完整事件轨迹做逐条 diff。

## 7. 持久化语义与恢复边界

| 模式 | 实现语义 | 已验证边界 |
| --- | --- | --- |
| Memory | 不写文件，仅作为功能和性能基线 | 进程退出即丢失，不作为可恢复模式 |
| Buffered | 写入 C++ 流，按批量或显式 `flush()` 刷新；普通 flush 不执行 fsync | 子进程 `_exit` 崩溃场景中，未达到批量边界的命令不可恢复，明确允许丢失尾部 |
| Sync | 每次 append 都 flush 并 fsync；新单命令在外部发送前记录 | 子进程 `_exit` 后命令与订单仍可恢复；延迟显著受本地磁盘影响 |

恢复测试还验证：

- 快照与日志后缀恢复后，完整状态和状态哈希一致。
- 重复命令、重复成交在重启后仍被识别，不重复产生外部订单或成交。
- 合法文件尾半条记录被识别为截断并恢复到最后完整状态；中段损坏不会被静默接受。
- 频率限制时间戳随状态恢复，重启不会绕过频率窗口。
- 对本地 pending 订单执行网关核对；网关缺少对应订单时进入 `ReconcileRequired`。
- 恢复期间禁止业务重发；测试明确断言外部新单数不会因恢复增加。

这些结果验证进程崩溃和本地文件语义，不等于机器掉电、磁盘故障或跨站点灾难恢复保证。

## 8. 性能结果

### 8.1 方法与目标

- 风控每轮 100,000 次；Memory 和 Buffered 每轮 20,000 个订单；Sync 每轮 1,000 个订单；均执行五轮。
- `command_to_accept` 从提交命令开始，到模拟网关回报被 OMS 应用并达到 Accepted 为止，包含当前调用路径中的风控、OMS、日志和回报处理。
- Buffered 基准批量参数为 64；Sync 每条日志执行 flush 和 fsync。
- 只有同步风控和 Memory 套用设计目标；Buffered、Sync 和 QuickFIX 仅报告实测值。
- 下表全部使用原始纳秒值，保留最差轮次，不隐藏离群结果。

### 8.2 同步风控

本轮模式为 `stp-index`，账户中保留 1,000 笔非交叉活动卖单；非交叉新买单通过最优相反限价索引完成 STP 检查，而不是扫描全部相反活动单。该结果不代表所有订单簿形状都具有相同延迟。

| 轮次 | 样本 | P50 ns | P95 ns | P99 ns | P999 ns |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 100,000 | 248 | 351 | 486 | 644 |
| 1 | 100,000 | 262 | 348 | 486 | 601 |
| 2 | 100,000 | 263 | 291 | 470 | 738 |
| 3 | 100,000 | 262 | 400 | 529 | 707 |
| 4 | 100,000 | 263 | 293 | 468 | 622 |
| **五轮中位数** | — | **262** | **348** | **486** | **644** |

目标：P99 ≤ 5,000 ns，P999 ≤ 20,000 ns。结果：**通过**。

### 8.3 模拟网关 Memory 模式

| 轮次 | 样本 | P50 ns | P95 ns | P99 ns | P999 ns |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 20,000 | 4,456 | 9,082 | 16,353 | 66,688 |
| 1 | 20,000 | 3,421 | 6,779 | 11,548 | 36,893 |
| 2 | 20,000 | 3,480 | 5,680 | 9,476 | 51,920 |
| 3 | 20,000 | 3,369 | 5,759 | 9,384 | 27,333 |
| 4 | 20,000 | 3,360 | 5,433 | 9,378 | 36,296 |
| **五轮中位数** | — | **3,421** | **5,759** | **9,476** | **36,893** |

目标：P99 ≤ 50,000 ns，P999 ≤ 200,000 ns。结果：**通过**。最差单轮 P999 为 66,688 ns，仍低于目标。

### 8.4 模拟网关 Buffered 模式

| 轮次 | 样本 | P50 ns | P95 ns | P99 ns | P999 ns |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 20,000 | 6,435 | 21,397 | 33,258 | 61,757 |
| 1 | 20,000 | 6,395 | 22,094 | 34,073 | 61,459 |
| 2 | 20,000 | 6,581 | 22,067 | 34,565 | 60,984 |
| 3 | 20,000 | 6,408 | 23,317 | 35,502 | 66,127 |
| 4 | 20,000 | 6,385 | 21,553 | 34,784 | 62,908 |
| **五轮中位数** | — | **6,408** | **22,067** | **34,565** | **61,757** |

本项无预设通过阈值，不能引用 Memory 的达标结论。

### 8.5 模拟网关 Sync 模式

| 轮次 | 样本 | P50 ns | P95 ns | P99 ns | P999 ns |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 1,000 | 4,684,134 | 6,005,960 | 6,577,213 | 9,235,842 |
| 1 | 1,000 | 4,639,135 | 5,982,397 | 6,296,847 | 7,787,917 |
| 2 | 1,000 | 4,657,782 | 6,048,170 | 6,526,260 | 8,749,788 |
| 3 | 1,000 | 4,585,316 | 5,948,753 | 6,378,833 | 9,539,921 |
| 4 | 1,000 | 4,685,865 | 6,028,491 | 6,580,539 | 8,088,853 |
| **五轮中位数** | — | **4,657,782** | **6,005,960** | **6,526,260** | **8,749,788** |

Sync 的 P99/P999 中位数约为 6.526/8.750 ms。本项无预设通过阈值，其结果反映本机本地 NVMe/ext4 路径，不能套用 Memory 目标。

### 8.6 本地 QuickFIX 4.4 会话

该基准使用回环地址、MemoryStore 和内存 OMS，测量 `NewOrderSingle` 提交到收到并应用 `ExecutionReport(New)` 的延迟；不包含 Sync 文件日志。

| 轮次 | 订单数 | P50 ns | P95 ns | P99 ns | P999 ns |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 500 | 75,698 | 119,996 | 151,596 | 215,396 |
| 2 | 500 | 71,635 | 159,495 | 199,647 | 252,927 |
| 3 | 500 | 66,272 | 108,291 | 168,833 | 251,855 |
| 4 | 500 | 52,349 | 69,933 | 114,558 | 174,332 |
| 5 | 500 | 64,698 | 92,946 | 128,977 | 183,179 |
| **五轮中位数** | — | **66,272** | **108,291** | **151,596** | **215,396** |

合计 2,500 个订单全部 Accepted，重复外部订单数为 0；全样本 P50 为 65,715 ns。本项无预设通过阈值，不与内存模拟网关混用。

工业风控版本的原始输出见 [industrial_benchmark.log](evidence/industrial_benchmark.log)；QuickFIX 表保留既有本地基线，原始输出见 [fix_benchmark.log](evidence/fix_benchmark.log)，本轮未将其重新计为 OpenCTP 性能。

## 9. OpenCTP TTS 7×24 实际报撤单

第 9.1–9.6 节保留早期接口接入和未成交对手价订单的历史证据；其中的命令行参数、七项测试和“尚未成交”结论均不是当前最终状态。当前工业风控与唯一 IOC 成交闭环以第 9.7 节为准。

### 9.1 链路与安全边界

本次新增可选 `OpenCtpGateway` 和 `openctp_live`，实际路径为：

```text
命令 -> 同步风控 -> OMS 预留与命令去重 -> Sync 日志（flush+fsync）
     -> OpenCTP TTS 交易前置 -> OnRtnOrder/OnRtnTrade
     -> 有界回报队列 -> OMS 单写者应用
```

TTS 6.7.11 使用匹配的两参数 Trader 工厂、前置连接、认证、登录和结算确认。`ReqOrderInsert` 返回 0 只代表请求提交，只有匹配的柜台回报才推进订单状态。程序默认只登录；只有显式 `--order` 和完整参数才报单，断线、超时和退出均不自动重发。

实际复现命令如下，配置文件只从本地读取，输出和证据不含账号、密码或 SDK 私有 flow：

```bash
# 仅登录与结算确认，不报单
./shifu exec "$P/build/release/openctp_live" \
  "$P/../../lib/config/openctp_tts724_trader.local.ini" \
  --flow "$P/build/release/runtime/openctp-login-flow"

# 用户明确授权的一笔模拟报撤单
./shifu exec "$P/build/release/openctp_live" \
  "$P/../../lib/config/openctp_tts724_trader.local.ini" \
  --flow "$P/build/release/runtime/openctp-order-flow" \
  --order --instrument rb2705 --exchange SHFE --price 2856 --quantity 1
```

登录模式实际返回 `ok=true`、`order_requests=0`，见 [openctp_login.log](evidence/openctp_login.log)。

### 9.2 实际订单结果

| 项目 | 实测结果 |
| --- | --- |
| 环境 | OpenCTP TTS 7×24 公网模拟环境，不是真实券商柜台 |
| 订单 | `SHFE rb2705`，买入开仓，限价 2856，1 手，GFD |
| 风控反例 | 非法 tick 返回 `InvalidTick`；11 手超过 10 手上限返回 `QuantityLimit`；两者外发订单均为 0 |
| 实际外发 | 新单 1 次，撤单 1 次 |
| 成交 | 0 笔 |
| 最终 OMS 状态 | `Canceled` |
| Gateway 错误 | 空 |
| 程序结果 | 成功，退出码 0 |

原始脱敏输出见 [openctp_order.log](evidence/openctp_order.log)。这证明当前链路在该模拟环境中可以完成报单、回报和撤单，不证明真实柜台、生产风控或所有合约均已验证。

### 9.3 单次下单延迟

计时应使用同一 `steady_clock`：T0 为 `Oms::submit` 前，T1 为首条匹配的柜台 `OnRtnOrder` 到达，T2 为 OMS 首次离开 `PendingNew` 并应用业务回报后。

| 分段 | 纳秒 | 换算 |
| --- | ---: | ---: |
| T0→T1：提交到首次柜台订单回调 | 214,530,360 | 214.530 ms |
| T1→T2：回调排队到 OMS 应用 | 3,590,887 | 3.591 ms |
| T0→T2：提交到 OMS 首次应用业务回报 | 218,121,247 | 218.121 ms |

T0→T1 包含本地同步风控、Sync fsync、请求发送、公网传输和模拟柜台处理，不是纯网络延迟。T1→T2 还包含在线驱动 1 ms 轮询休眠。只有一笔样本，因此不计算 P50/P95/P99/P999，也不与第 8 节本地微基准混合排名。

### 9.4 本次发现的保守核对标记与修正

实际输出的 `reconcile_required=1` 被原样保留。代码路径分析表明，首版实现把 CTP 已知的初始 `OrderStatus=Unknown` 也保守标记为 `ReconcileRequired`；该标记不会把后续合法 `Accepted/Canceled` 回报撤销，最终订单仍成功进入 `Canceled`，但会产生多余的待核对标记。

当前源码已改为：已知初始 `Unknown`、`NotTouched/Touched` 和等待成交的 `AllTraded` 不直接触发核对，真正无法识别的状态才进入 `ReconcileRequired`。修正后执行了 Release 7/7 和三种 Sanitizer 的 OpenCTP 离线直测；后续经用户另行授权的对手价订单实际输出 `reconcile_required=0`，见第 9.6 节。

### 9.5 风控保护措施

| 保护 | 当前行为 | 验证范围 |
| --- | --- | --- |
| 字段与合约 | 拒绝空 ID、非正价格/数量、未知合约和非法买卖方向；检查 tick、lot、价格带和偏离 | `core_tests`、OpenCTP 转换测试 |
| 分层额度 | 账户、策略、合约分别限制订单数量/金额、持仓和报单频率；统计实际与预留日成交额 | 核心、恢复和随机模型 |
| 资金与持仓 | 默认禁止透支和卖空；使用期货乘数、保证金和手续费计算预留；显式区分今/昨仓和平仓方向 | `core_tests`、恢复和随机模型 |
| 最坏在途暴露 | 风险检查计入活动单的最坏成交后仓位和冻结资源，不把未成交当作零风险 | `core_tests`、随机模型 |
| 自成交与 STP | 拒绝同策略对手单、对手价与相反活动单以及限价交叉；派生价格索引避免非交叉场景全簿扫描 | `core_tests`、百万随机与 `stp-index` 基准 |
| 行情与回放 | 要求行情新鲜、非零且买卖价有效；只有本次 TTS 模拟配置显式允许 replay 行情 | 核心测试与在线只读/IOC 链路 |
| 数值溢出 | 金额、成交和数量运算使用宽整数及边界检查；价格与费率严格转换，柜台非整元 Available 单独保守转换 | `core_tests`、OpenCTP 107 项直测 |
| 风险预留 | 风控通过后、Sync 持久化和外发前冻结；拒单/撤单/全成释放，部分成交只转已成交部分，IOC 迟到成交不重复释放 | 核心、恢复和随机模型 |
| 幂等与状态机 | `command_id` 和 `report_id` 去重，同 ID 不同内容拒绝；非法/乱序状态迁移不修改业务状态 | 核心、恢复、百万随机测试 |
| 并发与背压 | 业务状态仅由 OMS 单写者修改，SDK 回调进入有界队列，不直接改订单 | Release/TSan 及完整在线链路 |
| 快照与对账 | 合约、保证金、费率、资金、持仓、订单和成交串行完整查询；空结果仅在完整分页响应后有效 | `reconcile_tests`、OpenCTP 在线只读 |
| Kill switch | 快照冲突、背压或不可核对状态阻止新单；恢复与重连不自动撤单、重发或追单 | 核心、恢复、对账测试 |

本地账户仍使用整数资金单位。柜台 `Available` 若出现非整元金额，只在距整数不超过 `1e-6` 时吸收浮点误差，否则向下取整，避免高估可用资金；该值用于风险约束和本次证据核验，不是精确到分的生产账务。

### 9.6 对手价买单与柜台状态查询

用户随后明确授权仅再尝试一笔对手价期货买单。买入对手价映射为 `THOST_FTDC_OPT_AskPrice1`，请求 `LimitPrice=0`；`--price 10000` 只作为本地风控和资金预留预算，不是柜台限价，也不限制实际成交价格。对手价模式不自动撤单。

```bash
./shifu exec "$P/build/release/openctp_live" \
  "$P/../../lib/config/openctp_tts724_trader.local.ini" \
  --flow "$P/build/release/runtime/openctp-counterparty-flow" \
  --order --counterparty --instrument rb2705 --exchange SHFE \
  --price 10000 --quantity 1
```

| 项目 | 实测结果 |
| --- | --- |
| 实际外发 | 新单 1 次，撤单 0 次，重试 0 次 |
| OMS 状态 | `Accepted`，`reconcile_required=0` |
| `ReqQryOrder` | 查询完成并找到对应 `OrderRef`；状态 `NoTradeQueueing` |
| 柜台订单数量 | 总量 1，已成交 0，剩余 1 |
| `ReqQryTrade` | 查询完成，0 笔、0 手 |
| 柜台回显价格类型 | `LimitPrice`，与本地外发的 `AskPrice1` 不同，原样保留 |
| 买入结论 | **未成交，不能视为成功买入；当前仍有 1 手模拟挂单** |
| 程序结果 | 按未成交返回退出码 1，不是进程崩溃 |

本次提交到首条 `OnRtnOrder` 为 117,143,473 ns（117.143 ms），首条回调到 OMS 首次应用业务回报为 43,783,633 ns（43.784 ms），合计 160,927,106 ns（160.927 ms）。该样本仍包含 Sync fsync、公网和模拟柜台处理，不计算 P99。

查询只用于观察，不用空成交集覆盖 OMS。成交确认要求柜台订单为 `AllTraded` 且订单/成交查询数量一致，不要求柜台回显价格类型保持 `AskPrice1`。原始脱敏输出见 [openctp_counterparty_order.log](evidence/openctp_counterparty_order.log)。

### 9.7 唯一授权旧单撤销与 IOC 成交闭环（最终）

本轮严格限定为撤销唯一的旧 `SHFE rb2705` 买开 1 手活动单一次，再以观察到的卖一价提交一笔同合约、同方向、同数量的 IOC 限价新单。新单没有任意价格或数量参数，断线、超时、快照不完整和查询失败均不触发重试、改单、补撤或追单。

| 步骤 | 实际结果 | 脱敏证据 |
| --- | --- | --- |
| 撤单前只读 | 完整快照发现一个旧活动单；没有外发新单或撤单 | [industrial_openctp_readonly.log](evidence/industrial_openctp_readonly.log) |
| 唯一旧单撤销 | OMS 与柜台回报均为 `Canceled`，成交 0，外部新单 0、撤单 1；最终快照因历史同 OrderRef 被错误映射而报 `duplicate broker order identity`，当次 `ok=false` | [industrial_openctp_cancel_old.log](evidence/industrial_openctp_cancel_old.log) |
| 撤单后只读 | 修复身份映射后重启：快照完整，活动单 0、待对账 0、`snapshot_apply_code=0`，回放行情新鲜，外部操作 0 | [industrial_openctp_post_cancel_readonly.log](evidence/industrial_openctp_post_cancel_readonly.log) |
| 唯一 IOC 新单 | 以观察到的卖一价 3019 买开 1 手；本地 OMS `Filled`，TradeID `675`，成交 1 笔，多头 0→1、空头保持 0，外部新单 1、撤单 0；提交到首次订单回调 79,097,071 ns（79.097 ms） | [industrial_openctp_order.log](evidence/industrial_openctp_order.log) |
| IOC 当次最终查询 | 柜台 Available 为非整元，原严格整数转换拒绝快照，故当次 `ok=false`、`broker_status=Missing`；这不是拒单或未成交，也不能单独作为完整闭环 | [industrial_openctp_order.log](evidence/industrial_openctp_order.log) |
| 最终只读交叉核验 | 修复资金转换后不再报单：快照完整，TradeID `675` 对应柜台订单 `Filled`、订单量/累计成交量均 1、成交价 3019；当前多头 1、空头 0，活动单 0、待对账 0，外部操作 0 | [industrial_openctp_final_readonly.log](evidence/industrial_openctp_final_readonly.log) |

最终只读输出的整数可用资金为 9,997,883，低于报单前 10,000,000；这是按第 9.5 节规则转换后的风险资金，不声称等于柜台原始小数的精确账务值。原始 IOC 进程中的本地试算值 9,997,882 也原样保留，不用后验只读结果覆盖历史日志。

身份修复优先使用 `TradingDay + ExchangeID + OrderSysID`，缺少系统单号时才使用完整 Front/Session/OrderRef 绑定；仅在全部绑定字段一致时继承本地订单 ID，避免历史同引用订单被误判为重复。资金修复不影响价格、数量、费率或成交的严格校验。

以上证据组合证明唯一 IOC 已在 TTS 模拟柜台成交并完成只读交叉核验，但不把当次返回 `ok=false` 的在线进程描述为“程序一次通过”。没有再次执行 `--cancel-old` 或 `--order`。

## 10. Sanitizer 结果与 TSan 例外

| 构建 | 最终 CTest | 总耗时 | 选项/范围 | 证据 |
| --- | ---: | ---: | --- | --- |
| Release | 8/8；OpenCTP 107/107 | 10.81 s | 无 Sanitizer | [industrial_release_ctest.log](evidence/industrial_release_ctest.log)、[industrial_openctp_direct.log](evidence/industrial_openctp_direct.log) |
| ASan | 8/8 | 19.81 s | `detect_leaks=1:abort_on_error=1`；无沙箱预加载冲突 | [industrial_asan_ctest.log](evidence/industrial_asan_ctest.log) |
| UBSan | 8/8 | 13.75 s | `halt_on_error=1:print_stacktrace=1` | [industrial_ubsan_ctest.log](evidence/industrial_ubsan_ctest.log) |
| TSan | 8/8，带既有限定例外 | 34.33 s | `RelWithDebInfo`、无沙箱干扰；仅 FIX 测试加载原 suppression | [industrial_tsan_ctest.log](evidence/industrial_tsan_ctest.log) |

未加 suppression 时，TSan 在 QuickFIX 头文件 `Mutex.h` 的 `FIX::Mutex::lock()` 报告数据竞争，原始失败见 [tsan_ctest_unsuppressed_failed.log](evidence/tsan_ctest_unsuppressed_failed.log)。测试会在活跃会话上控制序列号以构造重发场景，触发该上游互斥锁路径。

项目只对 TSan 下的 `fix_gateway_tests` 加载 `tests/tsan.supp`， suppression 仅限：

```text
race:FIX::Mutex::lock
race:FIX::Mutex::unlock
```

因此，TSan 结论必须附带此范围：其余测试未应用该 suppression，FIX 测试是在屏蔽上述上游路径后通过。**不得将该结果描述为 QuickFIX 上游无数据竞争，也不得把 suppression 当作项目代码竞争修复。**

## 11. 中间失败与处理

中间失败证据保留用于审计，不计入最终结果：

| 中间问题 | 原因与处理 | 最终状态 |
| --- | --- | --- |
| ASan GapFill 用例检查 `exec-open-order-gap` 数量失败 | 异步执行回报尚未可观察即断言；改为等待可观察状态后再检查 | 最新 ASan 8/8 通过 |
| UBSan 序列号碰撞断言失败 | 构建目录中的 FIX 二进制未反映最新源码；强制重建相关源文件并复验 | 最新 UBSan 8/8 通过 |
| TSan 报告 QuickFIX Mutex 竞争 | 保留未抑制失败证据，添加仅限上游锁路径和 FIX 测试的 suppression | 最新 TSan 在明确例外下 8/8 通过 |
| OpenCTP 接入后 TSan 的 FIX 测试报告 `sbox.so` close/recv 竞争 | 报告位于工具沙箱拦截层；保留失败日志并在无沙箱预加载环境复验，未增加 suppression | 无沙箱 TSan 8/8 通过 |
| OpenCTP 实际运行出现多余 `ReconcileRequired` | 已知初始 `Unknown` 被过严标记；修正状态处理并离线回归 | 后续只读与 IOC 链路均为 0 |
| 全市场合约查询超时 | TTS 全市场查询未在超时内完成；合约、保证金和费率改为目标合约范围，订单/成交仍按账户完整查询 | 只读快照完整，未发生外发操作 |
| 撤单后最终快照身份重复 | 裸 OrderRef 让历史同引用订单继承当前订单 ID；改为完整交易日、交易所、会话和系统单号绑定 | 独立只读确认旧单 Canceled、活动单 0，不重复撤单 |
| IOC 当次最终资金快照失败 | 成交后柜台 Available 为非整元；新增仅用于可用资金的保守转换和回归测试 | 不重发订单；独立只读确认 TradeID 675、Filled 和持仓 |
| 百万随机 Release 超时 | 大量非交叉相反活动单触发 STP 全扫描；新增派生最优价格索引并在恢复后重建 | 未提高超时；最终 Release 随机测试约 7.54 秒 |

早期原始日志为 [asan_ctest_gapfill_failed.log](evidence/asan_ctest_gapfill_failed.log)、[ubsan_ctest_stale_failed.log](evidence/ubsan_ctest_stale_failed.log)、[tsan_ctest_unsuppressed_failed.log](evidence/tsan_ctest_unsuppressed_failed.log)、[openctp_tsan_ctest.log](evidence/openctp_tsan_ctest.log) 和 [openctp_order.log](evidence/openctp_order.log)。本轮额外保留 [industrial_openctp_cancel_old.log](evidence/industrial_openctp_cancel_old.log)、[industrial_openctp_order.log](evidence/industrial_openctp_order.log)、[industrial_openctp_post_order_funds_diagnostic.log](evidence/industrial_openctp_post_order_funds_diagnostic.log) 及修复后的只读证据。

## 12. 明确限制与未覆盖范围

- 使用确定性模拟网关、本地 QuickFIX 4.4 和 OpenCTP TTS 7×24 公网模拟环境；TTS 行情明确标记为 replay，未连接真实券商、交易所或生产柜台。
- 在线 mutation 驱动只保留固定旧单撤销和固定 IOC 限价新单；不开放任意对手价、价格或数量参数，不支持真实生产报单、改单、组合订单或组合保证金。最终成交样本只有一笔，不构成稳定性或延迟分位数证明。
- 本地风险账务使用整数单位；柜台非整元 Available 的保守向下转换适合限制风险，但不是精确小数总账，生产接入前仍需统一资金精度并覆盖结算、费用和出入金。
- 柜台终态历史不会静默转化为本地策略成交；只有已知本地订单及显式收养的活动外部订单进入对账。完整快照失败会阻止新单，不用空结果覆盖本地状态。
- 断线、超时、恢复和查询不完整均不会自动重发、改单、补撤或追单；无法核对的订单需要 `ReconcileRequired` 和后续人工/外部流程。本次 IOC 成交核验由当次异步成交证据与修复后的独立只读查询共同组成。
- 不含多活、跨机房强一致、DPDK、RDMA，也未验证公网抖动、交换机、网卡或内核旁路路径。
- Sync 测试证明当前进程崩溃场景下的持久化边界，不宣称所有硬件/操作系统故障下零丢失；Buffered 明确可能丢失尾部。
- 性能来自单台开发机，未做 CPU 绑核、固定频率或多机对照；STP 索引基准有特定订单簿形状，Sync、Buffered、QuickFIX 结果不能套用 Memory 性能目标。
- 随机模型自动比较最终状态哈希和关键计数，未保留完整事件序列做独立逐条比较。
- TSan 的 QuickFIX suppression 是已披露例外，不是上游问题修复。

## 13. 验收建议与状态

建议人工验收时重点检查：

1. 原始日志中的检查数、哈希、每轮性能数据和最终 8/8 门禁是否与本报告一致。
2. Memory 与 Sync 的持久化边界是否符合使用预期，尤其是 Buffered 可丢尾部和 Sync 毫秒级延迟。
3. 是否接受柜台非整元 Available 仅保守转换为整数风险资金；若要求精确小数账务，当前实现不能视为生产完成。
4. 是否接受两次 mutation 当次最终查询均失败、随后以只读证据完成交叉核验的审计口径；不得删除失败日志或重复执行已授权操作。
5. TSan 第三方 suppression 是否可接受；若要求完全无抑制，则当前 QuickFIX TSan 项不能视为通过。
6. 是否接受仅覆盖 OpenCTP TTS 回放模拟、未覆盖真实柜台、改单、多活和跨站点一致性的范围。
7. 是否认可旧挂单已撤销且唯一 IOC 新单已成交；当前无需也不应再发送撤单或新单。

**当前状态：等待人工验收。验收前不更新 STAR 简历中的项目二成果描述。**

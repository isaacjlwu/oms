# 订单执行与实时风控系统（OMS / EMS / Risk）

面向低延迟交易链路的执行核心：策略信号进入 EMS 切片后，必须经过事前风控、OMS 状态机与交易网关，再接收交易所回报；订单、资金、持仓的唯一权威状态由 OMS 维护，事中风控、对账、审计和指标全部旁路运行。

代码按 `domain / risk / oms / gateway / ems` 组织，`apps/` 提供基准、场景和实盘/模拟接入入口，`tests/` 覆盖状态机、幂等、风控、恢复、对账、主备切换、EMS 算法与共享内存恢复。

## 1. 架构总览

```
策略 / EMS                           market_data_feed 行情
   │ 父单                              │ MarketSnapshot
   ▼                                   ▼
┌──────────────────────────────────────────────────────────────┐
│ EMS：TWAP / VWAP / POV / 冰山单                                │
│   ├─ 子单只通过 Oms::submit 下发，不直接碰网关                    │
│   └─ EmsStore：POSIX 共享内存，重启恢复父单进度                   │
├──────────────────────────────────────────────────────────────┤
│ RiskEngine：事前风控（OMS 写线程内联）                           │
│   资金/持仓/价格/频率/撤单率/自成交/组合敞口/单日亏损               │
├──────────────────────────────────────────────────────────────┤
│ OMS：单写者状态机                                              │
│   订单 / 资金 / 持仓 / 预留 / 幂等 / 命令日志 / 快照恢复           │
├──────────────────────────────────────────────────────────────┤
│ TradeGateway                                                 │
│ Simulated / QuickFIX 4.4 / OpenCTP TTS / matching_engine 撮合│
└──────────────────────────────────────────────────────────────┘
           │ ExecutionReport / BrokerSnapshot
           ▼
 旁路：IntradayRiskMonitor / Reconciliation / Audit / Metrics
```

数据流：

1. 策略或 EMS 生成 `NewOrderCommand`，提交给 OMS。
2. OMS 在写线程内串行执行事前风控，返回拦截决策或建立资金/持仓预留。
3. OMS 把订单写入 journal，生成确定性订单号并通过 `TradeGateway` 报单。
4. 交易所/柜台回报进入 OMS，按 `report_id` 去重、处理乱序和迟到确认，统一更新订单、资金、持仓。
5. 旁路模块消费 OMS 状态，做在途敞口监控、强平/熔断、盘后对账、审计导出和延迟统计。

### 术语说明

| 名词 | 含义 |
| --- | --- |
| `Command` | 进入 OMS 的写操作：下单、撤单、kill switch。同一 `command_id` 重复提交返回首次结果。 |
| `Result` | 命令处理结果：`Ok`、`RiskRejected`、`CommandConflict`、`InsufficientCash`、`JournalError` 等。 |
| `RiskPlan`（预留计划） | 事前风控通过后给出的资源冻结清单：保证金、手续费、占用资金；平仓单还会冻结对应持仓。 |
| `Order` | OMS 维护的订单：原始命令、累计成交、剩余量、交易所订单号、状态和预留。 |
| `Trade` | 成交记录：成交号、订单号、价格、数量、方向、开平。 |
| `Position` | 按合约和 `Open / CloseToday / CloseYesterday` 分桶的持仓与冻结平仓量。 |
| `Report`（回报） | 交易所/柜台推送的订单与成交状态消息（FIX `ExecutionReport`、CTP `OnRtnOrder/OnRtnTrade`），包括 `Accepted`、`Rejected`、`Trade`、`Canceled`、`ReconcileRequired` 等；不是请求-响应式的“回包”。 |
| `Journal / Snapshot` | 命令/回报日志与恢复点；启动时加载快照并重放日志尾部。 |
| `BrokerSnapshot` | 柜台查询快照：资金、持仓、在途订单、成交，用于断线恢复与盘后对账。 |
| `ReconcileRequired` | 请求已发出但结果未知时的显式状态；禁止自动重发，先向柜台核对。 |
| `Kill switch` | 全局/账户/策略级禁止新命令的开关，只由 OMS 执行。 |
| `父单 / 子单` | EMS 的切片单位：父单描述总量和算法，子单是进入 OMS 的原子订单。 |
| `EmsStore` | EMS 的 POSIX 共享内存表：保存父单请求与进度，进程重启后恢复。 |
| `TWAP` | 时间加权平均价格：把父单按时间均匀切片，分散成交时点、降低单点冲击。 |
| `VWAP` | 成交量加权平均价格：按给定成交量曲线分配每片数量，使成交均价贴近市场 VWAP。 |
| `POV` | 按市场成交量的固定参与率（`participation_ppm`）发子单，成交节奏跟随市场。 |
| `冰山单` | 只暴露 `child_quantity` 的可见量，成交一片再补一片，隐藏父单总量。 |
| `审计留痕` | 命令、回报、处理结果与对账差异按序落盘、可回放核对；本项目由 journal 与 Audit CSV 提供。 |

### 订单状态机

订单状态由 `OrderStatus` 定义，只有 OMS 写线程能推进。回报先按 `report_id` 去重，再按当前状态校验迁移是否合法。

```mermaid
stateDiagram-v2
    [*] --> PendingNew: 风控通过并完成资金/持仓预留
    PendingNew --> Accepted: Accepted 回报
    PendingNew --> PartiallyFilled: Trade 回报（未全成）
    PendingNew --> Filled: Trade 回报（累计=委托量）
    PendingNew --> Rejected: Rejected 回报 / 网关发送失败
    PendingNew --> PendingCancel: 撤单命令
    PendingNew --> Canceled: Canceled 回报
    Accepted --> PartiallyFilled: Trade 回报
    Accepted --> Filled: Trade 回报（累计=委托量）
    Accepted --> Canceled: Canceled 回报
    Accepted --> PendingCancel: 撤单命令
    PartiallyFilled --> Filled: Trade 回报（累计=委托量）
    PartiallyFilled --> Canceled: Canceled 回报
    PartiallyFilled --> PendingCancel: 撤单命令
    PendingCancel --> Canceled: Canceled 回报
    PendingCancel --> Accepted: CancelRejected（无成交）
    PendingCancel --> PartiallyFilled: CancelRejected（已有成交）
    PendingCancel --> Filled: 迟到成交补齐
    Canceled --> Filled: 撤单后迟到成交补齐
    Filled --> [*]
    Canceled --> [*]
    Rejected --> [*]
```

| 事件 | 处理规则 |
| --- | --- |
| `Accepted` | 只做 `PendingNew → Accepted`；`PartiallyFilled` / `PendingCancel` 收到视为迟到确认，不改状态；终态收到按非法迁移拒绝。 |
| `Rejected` | 只接受未成交的 `PendingNew → Rejected`，并释放预占。 |
| `Trade` | 允许 `PendingNew / Accepted / PartiallyFilled / PendingCancel / Canceled`；累计量必须等于本地累计加本笔，`leaves = 委托量 - 累计`，否则整笔拒绝。全成转 `Filled`（含撤单后补齐）；部分成交在 `PendingCancel` 保持原状态。 |
| 撤单命令 | 非终态且非 `PendingCancel` 时 → `PendingCancel`；终态或重复撤单返回 `InvalidState`。 |
| `Canceled` | 非终态 → `Canceled`，释放剩余预占。 |
| `CancelRejected` | 只有 `PendingCancel` 可接，按累计成交量回落到 `Accepted` 或 `PartiallyFilled`。 |
| `ReconcileRequired` | 不改变 `OrderStatus`，把订单加入 `reconcile_required` 并触发全局 kill switch；向柜台核对后用 `adopt_order` 收尾。 |

补充：同一 `report_id` 内容一致返回 `duplicate`，内容不同返回 `ReportConflict`；成交按 `trade_id` 去重。撤单后的迟到成交仍会记账，但不会把已撤订单重新变成活动订单。

### 订单、资金、持仓的关系

三者不是三份独立账本，而是“订单驱动、资金和持仓跟随”的关系：

- **订单是唯一写入口**：每次资金或持仓变化都能追溯到一条下单命令或一条成交回报，没有旁路修改。
- **资金**：`Account.cash` 是实际权益；`buy_reserved` 是活动订单冻结的购买力，其中 `margin_reserved`（保证金）和 `fee_reserved`（手续费）是它的子账。可用资金 = `cash - buy_reserved`。
- **持仓**：按合约和 `long_today / long_yesterday / short_today / short_yesterday` 四桶记账；每个桶的 `close_reserved` 是活动平仓单冻结的数量，防止同一笔持仓被重复平掉。
- **订单**：各自保存预留量（`buy_reserved / margin_reserved / fee_reserved / close_reserved / turnover_reserved`），订单终结时一次性释放剩余预留。

OMS 增量维护以下不变量，恢复时从订单、成交和账户状态重建：

| 不变量 | 含义 |
| --- | --- |
| `account.buy_reserved = Σ 活动订单.buy_reserved` | 账户冻结资金等于所有未终结订单的冻结之和 |
| `position.bucket.close_reserved = Σ 该桶活动平仓单.close_reserved` | 持仓冻结量不会被重复平仓 |
| `order.buy_reserved = order.margin_reserved + order.fee_reserved` | 买单冻结由保证金和手续费组成 |
| `cash` 只在成交结算时变化 | 下单只冻结不扣款；撤单/拒单只释放。恢复时用柜台快照覆盖是显式例外 |

预留与释放的过程：

1. 事前风控通过后输出**预留计划**（代码中的 `RiskPlan`）：这笔单占用多少名义金额、多少保证金、多少手续费；平仓单还要冻结对应持仓。
2. OMS 按计划冻结资金和持仓，然后才写 journal、发网关。
3. 成交时按成交量释放对应预留并落账：开仓增加持仓、扣保证金和手续费；平仓减少持仓、释放冻结。
4. 订单进入 `Filled / Canceled / Rejected` 时释放所有剩余预留；网关直接拒单也会立即释放。

### 为什么用单写者

`Oms` 内部没有给订单、资金、持仓加锁，而是要求所有写操作在同一个写线程上串行执行：

- 网关回调只把回报放进有界队列（`BoundedReportQueue`），由写线程统一取出应用，不在回调线程改状态；
- 策略、EMS 只能调用 `submit()` 提交命令，监控、对账只读 `state()` 快照；
- 风控检查、预留、journal、报单在同一线程连续完成，不会出现“两个线程都通过资金检查、叠加后超限”的竞态；
- 命令和回报的应用顺序固定，journal 重放能得到相同的状态哈希，恢复和随机模型才能做确定性校验。

代价是单核吞吐上限和队列背压；换来的是无锁热路径、稳定的 P99 尾延迟和可回放的确定性状态。

### 关键设计

- **状态唯一权威**：订单、资金、持仓只能由 OMS 写线程修改（单写者），策略、EMS、风控、监控只读或提交命令；三者关系见上文“订单、资金、持仓的关系”。
- **命令幂等**：`command_id` 是写操作唯一键，重复提交返回首次结果；回报按 `report_id` 去重，迟到确认、撤单中成交、终态冲突都有明确处理。
- **事前风控内联**：风控在 OMS 写线程中同步执行，先产出预留计划（`RiskPlan`，含保证金、手续费和占用资金），冻结成功后才允许报单；复杂规则关闭时不会扫描历史成交。
- **预留与记账分离**：下单时冻结资金/持仓，成交后释放预留并落账；断线恢复时用柜台快照修正本地状态。
- **日志 + 快照 + 柜台核对**：journal 记录命令和回报，snapshot 缩短恢复时间，`ReconcileRequired` 保证“不确定是否报出”的订单不会被重复提交。
- **EMS 不越权**：EMS 只生成原子子单，不维护订单状态、不直接对接交易所；父单进度写入共享内存，进程重启后从下一片接着执行。
- **共享内存恢复**：`EmsStore` 使用 `shm_open + mmap(MAP_SHARED)`，每条父单一个 slot，CRC32 校验；写入先把 sequence 置 0，写完再 release 发布，避免读到半条状态。
- **旁路不阻塞交易**：事中监控、盘后对账、审计 CSV、延迟指标都从 OMS 状态采样，不进入下单主路径。
- **主备切换后必须对账**：`FailoverGateway` 在主网关连接/报单/查询失败时切到备用并重试一次；但失败请求可能已经到达柜台，所以切换后先向柜台核对订单，再决定是否重发，不能直接假设没报出去。
- **整数定点**：价格、数量、金额全部使用整数，避免浮点误差；确定性订单号与规则使恢复/回放可重复。

### 盘后对账与审计

对账入口是 `reconcile_with_broker(state, snapshot)`（`src/reconciliation.cpp`），只读比较本地状态与柜台 `BrokerSnapshot`，不修改任何一侧：

| 维度 | 比较内容 |
| --- | --- |
| 资金 | `account.cash` 差额；非零记为 cash break |
| 持仓 | 每个合约的 `long_today / long_yesterday / short_today / short_yesterday` 数量 |
| 订单 | 本地与柜台订单集合；逐单比较累计成交量、剩余量、状态；单边缺失或重复也记为 break |
| 成交 | 以 `trade_id`（缺省 `report_id`）为唯一键，比较订单号、合约、方向、价格、数量 |

任一柜台查询项不完整时，报告直接 `complete=false / matched=false`，不会输出“对账通过”。审计侧由 `summarize_audit()` 统计命令、订单、活动订单、成交、风控拒绝、待核对订单与 kill switch，`audit_csv()` / `write_audit_csv()` 导出 `order / trade / rejected` 三类明细；底层 `journal` 按序记录命令、预留计划（`RiskPlan`）、回报和网关结果，可重放复核。

边界：对账与审计目前是库函数 + CTest 覆盖（`tests/reconciliation_tests.cpp`），尚未接入 `apps/` 的定时盘后任务；对账只比较现金总额与持仓数量，不含冻结资金、`close_reserved` 和手续费明细；审计 CSV 也不包含操作员身份与审批流。

## 2. 目录与实现映射

### 2.1 公共契约与构建

| 文件 | 职责 |
| --- | --- |
| `include/oms/domain.h` | 统一类型：命令、回报、订单、成交、持仓、账户、风控配置、`OmsState`、`BrokerSnapshot`、状态哈希与字符串化 |
| `include/oms/market_data.h` | 行情快照 `MarketSnapshot`、行情消费与只读视图 |
| `include/oms/journal.h` | 命令/回报日志、快照读写、恢复与回放接口 |
| `include/oms/gateway.h` | `TradeGateway` 契约与确定性模拟网关 |
| `CMakeLists.txt` | `oms_core`、`oms_market`、可选 `oms_fix` / `oms_openctp` / `oms_matching_engine`、应用与测试 |
| `eBPF_utils/` | TC ingress/egress、`tcp_sendmsg` kprobe、CTP解析、SHM关联与T2O分位数统计 |
| `scripts/` | OpenCTP业务启动、环境选择、eBPF常驻服务、小时切片与12小时日志保留 |

### 2.2 执行与状态 `include/oms`, `src`

| 文件 | 职责 |
| --- | --- |
| `risk.h` / `src/risk.cpp` | `RiskEngine`：字段/合约/tick/lot、价格带与偏离、频率、撤单率、拒单率、持仓/敞口、资金/保证金、自成交、kill switch、组合总/净敞口、保证金使用率、单日亏损 |
| `oms.h` / `src/oms.cpp` | OMS 单写者：命令幂等、状态机、资金与持仓记账、预留释放、journal/snapshot、恢复、柜台对账、kill switch、规则热切换 |
| `journal.h` / `src/journal.cpp` | 带版本与 CRC 的日志、异步批量写、快照、恢复与重放 |
| `gateway.h` / `src/gateway.cpp` | 网关接口与 `SimulatedGateway`：可注入成交、拒单、撤单、查询失败与主备场景 |
| `fix_gateway.h` / `src/fix_gateway.cpp` | QuickFIX 4.4 会话、报单/撤单、执行报告映射、序号与 PossDup 处理 |
| `openctp_gateway.h` / `src/openctp_gateway.cpp` | OpenCTP TTS：登录、报单/撤单、成交与订单查询、只读核对 |
| `matching_engine_gateway.h` / `src/matching_engine_gateway.cpp` | 对接 matching_engine 确定性撮合引擎的网关 |
| `pnl.h` / `src/pnl.cpp` | 从成交流水重建净持仓、平均成本和已实现/未实现盈亏 |

### 2.3 执行算法与恢复

| 文件 | 职责 |
| --- | --- |
| `ems.h` / `src/ems.cpp` | 父单模型；TWAP、VWAP（成交量权重）、POV（参与率）、冰山单；子单提交、撤销、进度核对 |
| `ems_store.h` / `src/ems_store.cpp` | EMS 共享内存表：`shm_open + mmap`、按 `parent_id` 定位 slot、CRC32、torn-write 防护、容量满报错 |
| `failover_gateway.h` / `src/failover_gateway.cpp` | 主备网关：连接/报单/撤单/查询失败自动切换，备网关重试一次，回报转发 |

### 2.4 风控、对账与运维

| 文件 | 职责 |
| --- | --- |
| `intraday_risk.h` / `src/intraday_risk.cpp` | 事中监控：已实现/未实现盈亏、回撤、总/净敞口、保证金使用率；触发后 IOC 强平 + kill switch |
| `reconciliation.h` / `src/reconciliation.cpp` | 盘后对账：资金、持仓桶、订单累计/剩余/状态、成交逐项比对；不完整快照直接判不匹配；审计摘要与 CSV 导出 |
| `risk_control.h` / `src/risk_control.cpp` | 规则双缓冲发布、影子规则对比、订单到回报/成交延迟与成交额/撤单/拒单指标 |

### 2.5 应用与测试

| 文件 | 职责 |
| --- | --- |
| `apps/benchmark.cpp` | 风控 P50/P99/P999、Memory/Buffered/Sync 三种 OMS 落盘模式的命令到确认延迟 |
| `apps/fix_benchmark.cpp` | 本地 QuickFIX 会话报单延迟与重复外发检查 |
| `apps/scenario.cpp` | 端到端场景：下单、成交、撤单、风控拒绝、恢复、对账 |
| `apps/market_view.cpp` / `apps/market_consumer.cpp` | market_data_feed 行情 mmap journal 的只读视图与消费入口 |
| `apps/openctp_live.cpp` | OpenCTP TTS 实盘/模拟接入与只读核对 |
| `apps/live_strategy.cpp` / `live_risk.cpp` / `live_order_manager.cpp` | 基于POSIX SHM的OpenCTP多进程交易链路，支持忙轮询与独立CPU运行 |
| `tests/*.cpp` | 16 个 CTest：状态机、风控、EMS、恢复、对账、主备、行情、日志、随机模型、FIX、OpenCTP及实时流水线 |
| `evidence/` | 基准、CTest、ASan/UBSan/TSan、OpenCTP 联调日志；发布时可裁剪 |

## 3. 构建与测试

环境要求：Linux、CMake ≥ 3.24、C++20 编译器（GCC 14 / Clang 18 实测）、POSIX 共享内存与 `shm_open`。

最小构建（关闭外部网关依赖）：

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release \
  -DOMS_BUILD_QUICKFIX=OFF -DOMS_BUILD_OPENCTP=OFF -DOMS_BUILD_MATCHING_ENGINE=OFF
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure
```

启用 QuickFIX：

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DOMS_BUILD_QUICKFIX=ON
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure
```

构建选项：

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `OMS_BUILD_QUICKFIX` | ON | QuickFIX 4.4 网关；要求 `${OMS_REFERENCE_ROOT}/project/quickfix` 存在 |
| `OMS_BUILD_OPENCTP` | OFF | OpenCTP TTS 网关；要求 `${OMS_REFERENCE_ROOT}/lib/openctp` 与行情适配依赖 |
| `OMS_BUILD_LIVE_PROCESSES` | 随OpenCTP | 构建SHM策略/风控进程；开启OpenCTP时也构建OMS进程 |
| `OMS_BUILD_MATCHING_ENGINE` | OFF | matching_engine 确定性撮合网关；要求 `../matching_engine` |
| `OMS_SANITIZER` | 空 | `address` / `undefined` / `thread` |
| `OMS_MD_ROOT` | `../market_data_feed` | market_data_feed 行情根目录，用于 `oms_market` 与行情测试 |
| `OMS_REFERENCE_ROOT` | `../..` | QuickFIX / OpenCTP 等外部参考源码根目录 |

真实OpenCTP配置不从仓库分发账号或密码。首次运行时复制示例并填写自己的模拟账号：

```bash
cp config/openctp_sim.ini.example config/openctp_sim.ini
# 7x24环境对应 config/openctp_7x24.ini.example
```

`config/*.ini`、PCAP和日志均被忽略；`ctp_env.config`与`openctp_env.config`仅记录公开环境地址。

Sanitizer 示例：

```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DOMS_SANITIZER=address
cmake --build build/asan -j
ctest --test-dir build/asan --output-on-failure
```

## 4. 核心指标现状

测试环境：11th Gen Intel Core i7-11800H、31 GiB、Ubuntu 24.04、GCC 14.3、Release；除特别注明的多进程基准外，本机微基准未绑核、未固定频率，数值不能直接外推到托管机房。

### 4.1 延迟

| 指标 | 实测 |
| --- | --- |
| 事前风控（`stp-index`，含自成交索引） | P50 约 **0.23 μs**，P99 **0.46 μs**，P999 **0.55 μs**（2026-12-10 去掉热路径字符串分配后复测） |
| 本地命令处理：提交到模拟网关确认（Memory 模式） | P50 **3.42 μs**，P99 **9.48 μs**，P999 **36.89 μs** |
| 命令到网关确认（Buffered journal） | P50 6.4 μs，P99 **34.57 μs**，P999 **61.76 μs** |
| 命令到网关确认（Sync journal） | P50 **4.66 ms**，P99 **6.53 ms**，P999 **8.75 ms** |
| 本地 QuickFIX 回环报单 | P50 约 66 μs，P99 **129–200 μs**，P999 **174–253 μs**，2500/2500 接受、重复外发 0 |
| OpenCTP TTS 公网单笔 | 提交到首次回调约 **218 ms**（含公网、模拟柜台与 fsync，不作为性能指标） |
| 三进程 synthetic T2O | P50 **3.75–3.87 μs**，P99 **8.50–9.79 μs**，P999 **20.12–20.53 μs** |
| 三进程完整 K2O | P50 **22.86–23.89 μs**，P99 **600.06–637.41 μs**，P999 **1.001–1.006 ms** |

口径说明：`命令到网关确认` 是从 `submit()` 到模拟网关 `Accepted` 回报被 OMS 应用，覆盖风控、预留、journal 和回报处理，不含网络与真实柜台。T2O/K2O 均由 `strategy_engine` 的三进程、固定规则、单在途基准测量，不在 OMS 核心内统计；上表为 2026-12-11 十次独立百万行情的范围。

synthetic T2O 从用户态合成行情进入行情进程开始，只含两次 SHM、策略和 OMS 发单。完整 K2O 从 TCP 回环报文的 `SO_TIMESTAMPNS` 内核软件收包时刻开始，继续覆盖 epoll 唤醒、解码、标准化、Dispatcher 下游消费、两次 SHM、策略和 OMS `submit()` 返回；t4 使用同源 `CLOCK_REALTIME`。K2O 十轮均为 100 万订单和 100 万有效样本，错误、丢样、缺时间戳、Gap、重复及分发异常均为 0；max 为 73.79–175.62ms，未删除尾部离群值。

K2O 不包含网卡硬件时间戳、跨机 PTP、真实柜台或交易所链路，不能写成 wire-to-order 或 O2R。QuickFIX 回环是本机 `127.0.0.1` 上的真实 FIX 会话，包含编码、TCP、会话和回报映射，用于验证协议链路，不代表生产网络延迟。完整链路和逐轮 JSON 见 strategy_engine 的 README。

风控和 Memory 模式都在单进程内，不写文件，也没有跨线程锁竞争；P99/P999 的抬升主要来自内存分配（偶尔触发 `brk/mmap`）、map 查找、缓存未命中、时钟和中断开销。Sync 模式的毫秒级延迟来自每条日志 `fsync`，Buffered 模式则来自每 64 条批量写文件。

风控热路径的账户/合约查找键改为线程本地复用缓冲，并用 `string_view` 做异质查找，单笔检查不再分配字符串；回报和行情队列的 `drain` 也复用批次缓冲。OMS 状态容器本身仍是 `std::map`，新订单/命令插入仍会分配节点，这部分属于后续池化或 flat map 改造范围。

### 4.2 OpenCTP真实链路T2O（eBPF）

2026-12-12使用真实OpenCTP模拟柜台完成两轮各1000笔测试。T2O统一定义为：**触发行情首个TCP分段的TC ingress时刻 → 对应`OrderRef`订单报文的TC egress时刻**，使用`CLOCK_MONOTONIC`。终点不是交易所收到或成交回报，也不包含TC之后的qdisc、驱动和硬件发送，不宣称硬件last-bit时间戳。

四个业务进程采用忙轮询和不同物理核：MD CPU2、策略CPU4、风控CPU6、OMS CPU9；collector用户态与日志守护固定CPU0。行情按六个标量字段精确关联，订单按`OrderRef`精确关联；每轮1000/1000订单及`tcp_sendmsg`匹配，`dropped/unmatched/invalid_latency/observer_overrun`均为0，未删除最大值。

| 指标 | 第一轮（1000笔） | 第二轮（1000笔） |
| --- | ---: | ---: |
| P50 | **233.330 μs** | **404.496 μs** |
| P90 | **342.550 μs** | **901.563 μs** |
| P99 | **488.309 μs** | **1.985 ms** |
| P99.9 | **850.263 μs** | **3.482 ms** |
| 平均值 | **254.312 μs** | **527.676 μs** |
| 最大值 | **3.014 ms** | **5.049 ms** |

两轮结果同时保留，第一轮的488.309μs P99不作为稳定保证。忙轮询使两段SHM等待保持在几十微秒以内，但第二轮长尾主要转移到TC ingress→MD回调、OMS读取风控前和SDK发送路径；进程级`taskset`也会让MD/OMS主线程与SDK线程共享同一逻辑CPU，不能消除其CFS调度。第一轮3.014ms最大值中`send_new`整段占2.876ms；第二轮5.049ms最大值中`risk_published→send_enter`占2.819ms、TC ingress→MD回调占1.156ms，说明剩余瓶颈不是单一的SHM或TC前网络排队。

常驻采集由`scripts/quant-openctp-ebpf.service`和`openctp_ebpf_daemon.py`提供：systemd开机自启、异常重启、按自然小时写入`/var/log/quant-openctp/t2o-YYYYMMDD-HH.log`并保留最近12小时。常驻模式按网卡和MD/TD端口采集，避免OpenCTP DNS轮询导致漏包。

### 4.3 正确性与恢复

| 项目 | 结果 |
| --- | --- |
| Release CTest（含 QuickFIX、OpenCTP与实时流水线） | **16/16 通过** |
| 随机模型 | 每轮 100 万命令、2 轮、3,727,560 项检查、0 失败，双轮状态哈希一致 |
| 订单状态机 | 非法迁移接受数 0；重复/迟到/乱序回报均按预期处理 |
| 恢复 | 快照 + journal 尾部重放后状态哈希一致；`ReconcileRequired` 路径覆盖 |
| EMS 共享内存 | 冰山单/ TWAP 部分进度恢复后继续切片；容量满提交返回 `JournalError` 且不残留父单 |

### 4.4 尚未覆盖的指标

- 真实柜台订单到成交/回报延迟、有线网络硬件last-bit与生产环境P99/P999：当前真实T2O止于本方TC egress，不是柜台确认或生产有线链路指标。
- TPS、系统可用性、RTO：未做压测/故障切换时长统计。
- 滑点、成交率、撤单率、废单率：只有模拟场景计数，没有真实流动性样本。
- 期权希腊字母、组合保证金、跨品种集中度：未实现。

## 5. 边界与后续

- **EMS 单活跃网关**：当前子单进入单个 OMS，未实现多通道智能路由/拆单到多个柜台。
- **共享内存单写者**：`EmsStore` 没有跨进程写锁；恢复应在原进程退出后执行，行情快照需由上游重新喂入。
- **强平不等于成交**：事中风控只提交 IOC 平仓单，是否成交取决于柜台；主备切换也不会自动撤在途单。
- **盈亏不含费用**：`compute_pnl` 按成交价重建成本，手续费单独记账；单日亏损检查在开启时按成交流水重算，属于非热路径实现。
- **规则热更新不落 journal**：`Oms::set_risk_config` 只在 OMS 写线程生效，重启后需由应用重新下发。
- **衍生品风险**：支持期货乘数、保证金、手续费；没有期权希腊字母和交易所组合保证金优惠。

## 6. 作为独立开源仓库发布

本目录可以独立发布，保留 `include/`、`src/`、`apps/`、`tests/`、`eBPF_utils/`、`scripts/`、`config/*.example`、`CMakeLists.txt`、`README.md`、`design.md`。建议：

1. 不提交 `build/` 和完整 `evidence/` 日志；只保留可复现的汇总结果或精选样本。
2. `OMS_BUILD_QUICKFIX` 默认依赖外部 QuickFIX 源码；独立仓库建议改为 git submodule 或把默认值改为 OFF。
3. `OMS_BUILD_OPENCTP` / `OMS_BUILD_MATCHING_ENGINE` 依赖外部 SDK/仓库，发布时在 README 中标注获取方式，不携带厂商二进制。
4. 发布前补充 `LICENSE`、`.gitignore`、CI（至少 Release 构建 + CTest）和安全/合规说明。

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
| `RiskPlan` | 事前风控通过后的预留计划：保证金、手续费、占用资金、平仓量。 |
| `Order` | OMS 维护的订单：原始命令、累计成交、剩余量、交易所订单号、状态和预留。 |
| `Trade` | 成交记录：成交号、订单号、价格、数量、方向、开平。 |
| `Position` | 按合约和 `Open / CloseToday / CloseYesterday` 分桶的持仓与冻结平仓量。 |
| `Report` | 交易所/柜台回报：`Accepted`、`Rejected`、`Trade`、`Canceled`、`ReconcileRequired` 等。 |
| `Journal / Snapshot` | 命令/回报日志与恢复点；启动时加载快照并重放日志尾部。 |
| `BrokerSnapshot` | 柜台查询快照：资金、持仓、在途订单、成交，用于断线恢复与盘后对账。 |
| `ReconcileRequired` | 请求已发出但结果未知时的显式状态；禁止自动重发，先向柜台核对。 |
| `Kill switch` | 全局/账户/策略级禁止新命令的开关，只由 OMS 执行。 |
| `父单 / 子单` | EMS 的切片单位：父单描述总量和算法，子单是进入 OMS 的原子订单。 |
| `EmsStore` | EMS 的 POSIX 共享内存表：保存父单请求与进度，进程重启后恢复。 |

### 关键设计

- **状态唯一权威**：订单、资金、持仓只能由 OMS 单写者修改；策略、EMS、风控、监控只读或提交命令。
- **命令幂等**：`command_id` 是写操作唯一键，重复提交返回首次结果；回报按 `report_id` 去重，迟到确认、撤单中成交、终态冲突都有明确处理。
- **事前风控内联**：风控在 OMS 写线程中同步执行，输出 `RiskPlan` 后才允许报单；复杂规则关闭时不会扫描历史成交。
- **预留与记账分离**：下单时冻结资金/持仓，成交后释放预留并落账；断线恢复时用柜台快照修正本地状态。
- **日志 + 快照 + 柜台核对**：journal 记录命令和回报，snapshot 缩短恢复时间，`ReconcileRequired` 保证“不确定是否报出”的订单不会被重复提交。
- **EMS 不越权**：EMS 只生成原子子单，不维护订单状态、不直接对接交易所；父单进度可写入共享内存并在重启后继续。
- **共享内存恢复**：`EmsStore` 使用 `shm_open + mmap(MAP_SHARED)`，每条父单一个 slot，CRC32 校验；写入先把 sequence 置 0，写完再 release 发布，避免读到半条状态。
- **旁路不阻塞交易**：事中监控、盘后对账、审计 CSV、延迟指标都从 OMS 状态采样，不进入下单主路径。
- **主备切换仍以对账收尾**：`FailoverGateway` 在连接/报单/查询失败时切备并重试一次，但切换后仍需 OMS 对账，不能假设失败请求一定没有到达柜台。
- **整数定点**：价格、数量、金额全部使用整数，避免浮点误差；确定性订单号与规则使恢复/回放可重复。

## 2. 目录与实现映射

### 2.1 公共契约与构建

| 文件 | 职责 |
| --- | --- |
| `include/oms/domain.h` | 统一类型：命令、回报、订单、成交、持仓、账户、风控配置、`OmsState`、`BrokerSnapshot`、状态哈希与字符串化 |
| `include/oms/market_data.h` | 行情快照 `MarketSnapshot`、行情消费与只读视图 |
| `include/oms/journal.h` | 命令/回报日志、快照读写、恢复与回放接口 |
| `include/oms/gateway.h` | `TradeGateway` 契约与确定性模拟网关 |
| `CMakeLists.txt` | `oms_core`、`oms_market`、可选 `oms_fix` / `oms_openctp` / `oms_matching_engine`、应用与测试 |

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
| `risk_control.h` / `src/risk_control.cpp` | 规则双缓冲发布、影子规则对比、O2R/O2Trade 延迟与成交额/撤单/拒单指标 |

### 2.5 应用与测试

| 文件 | 职责 |
| --- | --- |
| `apps/benchmark.cpp` | 风控 P50/P99/P999、Memory/Buffered/Sync 三种 OMS 落盘模式的命令到确认延迟 |
| `apps/fix_benchmark.cpp` | 本地 QuickFIX 会话报单延迟与重复外发检查 |
| `apps/scenario.cpp` | 端到端场景：下单、成交、撤单、风控拒绝、恢复、对账 |
| `apps/market_view.cpp` / `apps/market_consumer.cpp` | market_data_feed 行情 mmap journal 的只读视图与消费入口 |
| `apps/openctp_live.cpp` | OpenCTP TTS 实盘/模拟接入与只读核对 |
| `tests/*.cpp` | 15 个 CTest：状态机、风控、EMS、EMS 恢复、事中监控、对账、账户级风控、主备、规则热更新、行情、日志、恢复、随机模型、场景、FIX |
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
| `OMS_BUILD_MATCHING_ENGINE` | OFF | matching_engine 确定性撮合网关；要求 `../matching_engine` |
| `OMS_SANITIZER` | 空 | `address` / `undefined` / `thread` |
| `OMS_MD_ROOT` | `../market_data_feed` | market_data_feed 行情根目录，用于 `oms_market` 与行情测试 |
| `OMS_REFERENCE_ROOT` | `../..` | QuickFIX / OpenCTP 等外部参考源码根目录 |

Sanitizer 示例：

```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DOMS_SANITIZER=address
cmake --build build/asan -j
ctest --test-dir build/asan --output-on-failure
```

## 4. 核心指标现状

测试环境：11th Gen Intel Core i7-11800H、31 GiB、Ubuntu 24.04、GCC 14.3、Release；本机微基准，未绑核、未固定频率，数值不能直接外推到托管机房。

### 4.1 延迟

| 指标 | 实测 |
| --- | --- |
| 事前风控（`stp-index`，含自成交索引） | P50 约 0.26 μs，P99 **0.486 μs**，P999 **0.644 μs** |
| 命令到网关确认（Memory 模式） | P50 **3.42 μs**，P99 **9.48 μs**，P999 **36.89 μs** |
| 命令到网关确认（Buffered journal） | P50 6.4 μs，P99 **34.57 μs**，P999 **61.76 μs** |
| 命令到网关确认（Sync journal） | P50 **4.66 ms**，P99 **6.53 ms**，P999 **8.75 ms** |
| 本地 QuickFIX 回环报单 | P50 约 66 μs，P99 **129–200 μs**，P999 **174–253 μs**，2500/2500 接受、重复外发 0 |
| OpenCTP TTS 公网单笔 | 提交到首次回调约 **218 ms**（含公网、模拟柜台与 fsync，不作为性能指标） |

### 4.2 正确性与恢复

| 项目 | 结果 |
| --- | --- |
| Release CTest（含 QuickFIX） | **15/15 通过**，约 9.7 s |
| 随机模型 | 每轮 100 万命令、2 轮、3,727,560 项检查、0 失败，双轮状态哈希一致 |
| 订单状态机 | 非法迁移接受数 0；重复/迟到/乱序回报均按预期处理 |
| 恢复 | 快照 + journal 尾部重放后状态哈希一致；`ReconcileRequired` 路径覆盖 |
| EMS 共享内存 | 冰山单/ TWAP 部分进度恢复后继续切片；容量满提交返回 `JournalError` 且不残留父单 |

### 4.3 尚未覆盖的指标

- 真实柜台 O2R/O2Trade、P99/P999 长尾：当前只有本地回环与 TTS 公网单笔，不能作为生产延迟。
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

本目录可以独立发布，保留 `include/`、`src/`、`apps/`、`tests/`、`CMakeLists.txt`、`README.md`、`design.md` 即可。建议：

1. 不提交 `build/` 和完整 `evidence/` 日志；只保留可复现的汇总结果或精选样本。
2. `OMS_BUILD_QUICKFIX` 默认依赖外部 QuickFIX 源码；独立仓库建议改为 git submodule 或把默认值改为 OFF。
3. `OMS_BUILD_OPENCTP` / `OMS_BUILD_MATCHING_ENGINE` 依赖外部 SDK/仓库，发布时在 README 中标注获取方式，不携带厂商二进制。
4. 发布前补充 `LICENSE`、`.gitignore`、CI（至少 Release 构建 + CTest）和安全/合规说明。

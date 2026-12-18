# web3-quant 架构设计 v0.3

> 版本记录：v0.1（2026-11-28）多进程 + Aeron，C++；v0.2（11-29）单进程多线程 + WASM 策略沙箱，C++；v0.3（11-30）语言改为 Rust + Python，架构不变。旧版原文在 `docs/ARCHITECTURE-v0.1.md`、`docs/ARCHITECTURE-v0.2.md`。
>
> 目标：LLM 7×24 不断产出中低频策略，经自动筛选后由实盘链路（行情、策略、风控、交易、监控）执行。

## 相对 v0.2 的变化

| 项 | v0.2 | v0.3 |
|---|---|---|
| 交易进程、回测 | C++20，CMake + vcpkg | Rust，cargo workspace |
| 策略 | C++，wasi-sdk 编译 | Rust，编译成 `wasm32-unknown-unknown`；LLM 写的那个 crate 禁止 unsafe |
| 宿主与模块的边界 | `abi.h`，两边用 `static_assert` 核对 | 在 sdk crate 里定义一次，宿主和模块共用 |
| 线程间通信 | 每对生产方 / 消费方一条 SPSC 队列，轮询加退避 | 每个线程一个有界通道作收件箱，阻塞等待 |
| 交易所接入 | 全部自己写，签名照 Python SDK 移植 | 币安官方 `binance-connector-rust`、Hyperliquid 官方 `hyperliquid-rust-sdk` 打底 |
| Python | 研究侧 | 不变：只用在研究侧和运维脚本，不进交易进程 |

不变的部分：线程划分、风控、OMS、执行算法、成交模型、对齐测试、LLM 闭环与晋级门、阶段划分。

为什么改：回测必须用编译型语言，而且要和实盘共用同一套库，所以 Python 不进交易进程。编译型的部分用 Rust 比 C++ 合适：wasmtime 本身是 Rust 写的；首发的两家交易所都有官方 Rust SDK；以后要给 Python 调用有 PyO3。策略也用 Rust 写，越界会 panic 并变成 trap，不会像 C++ 那样悄悄读到线性内存里的别的数据。

## 0. 已定决策

| # | 决策 | 理由 |
|---|---|---|
| D1 | **LLM 只在研究机上，不进下单链路** | LLM 负责写策略、跑回测；实盘只跑通过晋级门的产物，行为可复现、可回测 |
| D2 | **策略只输出目标仓位比例 [-1, 1]，不直接下单** | 仓位大小、下单、风控都在 core 统一做；LLM 写的代码碰不到资金规模 |
| D3 | **策略用 Rust 写，编译成 `wasm32-unknown-unknown` 的 .wasm；回测、模拟盘、实盘都用 wasmtime 加载同一个 .wasm** | 三处是同一份字节码，用哈希校验。浮点运算和数学函数（`libm` crate）都在模块里，换机器结果也逐位一致 |
| D4 | **业务逻辑做成与线程、传输无关的库** | trader 用进程内通道把库装配起来；backtest 用内存事件队列和模拟时钟装配同一套库，单线程、确定性地运行。以后跨机拆进程只改装配代码 |
| D5 | **core 线程是单写者确定性状态机** | 输入全部来自收件箱，时间也取自消息；按实际消费顺序把输入写进日志，就能逐条重放复现任何事故 |
| D6 | **交易所是持仓和订单的唯一真相** | 重启时先撤掉全部挂单，再拉快照重建状态，不持久化订单状态 |
| D7 | **v1 每个实盘策略独占一个子账户，不做跨策略轧差** | 风险隔离和盈亏归属都最简单；策略多到子账户不够用时再做虚拟持仓和轧差 |
| D8 | **v1 是单进程多线程的 trader，加一个独立的 risk-guard 进程；不用 Aeron，也不用消息中间件** | LLM 代码已由 WASM 沙箱隔离。自己的代码崩溃时靠 systemd 秒级拉起、D6 对账和交易所死人开关兜底 |
| D9 | **线程空闲时阻塞等待，不忙等、不绑核** | 中低频下延迟不是瓶颈。热路径仍按低延迟的规矩写（预分配、定点数、单写者），需要时再换成 SPSC 环形队列加忙等、绑核 |
| D10 | **WASM 每次调用限 fuel、限内存，回测和实盘用同一组上限** | 用 fuel 计量而不用墙钟超时：同样的输入在任何机器上，要么都超限，要么都不超，对齐测试不受机器负载影响 |
| D11 | **交易进程、回测、策略都用 Rust；Python 只用在研究闭环、数据下载和运维脚本上，不进交易进程** | 见上面「为什么改」 |

## 1. 部署形态

```
研究机（本机 Mac，没有任何交易所 Key）
  llm-loop (OpenEvolve，Python) ──▶ cargo 编译成 .wasm ──▶ backtest CLI ──▶ 打分，反馈给模型
  晋级流水线（Python）──▶ registry (Postgres)：代码、.wasm、sha256、指标、阶段
        │
        │  交易机只拉 APPROVED 状态的 .wasm，校验哈希后加载
        ▼
交易机（Linux，AWS 东京，靠近 Binance / OKX / Bybit / Hyperliquid）
  trader（Rust 单进程，systemd 管理，带 watchdog）
    io-<venue>  每家交易所一个 tokio 线程：行情 WS 和 REST 补数；下单、签名、限频、私有回报流
    strategy    一个线程跑全部 N 个 WASM 策略实例：已收盘 1m K 线 → TargetWeights
    core        单写者线程：事前风控 + OMS + 执行算法，输入写日志
    recorder    行情落 Parquet
    admin       tokio 线程，只监听 127.0.0.1 的 HTTP：/metrics、/state、/cmd；订单、成交、权益写 Postgres；喂 systemd watchdog
  risk-guard    Rust 独立进程，独立 Key，直连交易所
```

实盘和模拟盘的唯一区别：子账户配置里的 `mode = live | paper`。io 线程对 paper 子账户不调交易所的下单接口，改由 sim crate 按本线程手上的实时 Bbo 撮合，回报走同一条通道回到 core。

## 2. 线程与消息

### 2.1 收件箱

每个线程只有一个收件箱，消息类型是一个 enum（比如 `CoreIn`）。多个生产方各持一份同一个通道的 Sender。

| 收件箱 | 机制 | 谁往里写 | 内容 |
|---|---|---|---|
| core | `std::sync::mpsc::sync_channel`（有界） | io-<venue>、strategy、admin | 行情：Bbo、FundingMark、MdStatus；回报：Ack、Reject、Fill、Canceled、OrderStatus、AccountSnapshot；TargetWeights{strategy_id, bar_close_ts, [instrument_id, weight]}；运维命令：Halt、ReduceOnly、Flatten、Resume、EnableStrategy、DisableStrategy |
| strategy | 同上 | io-<venue>、core、admin | 已收盘的 1m Kline、FundingMark；每个策略的持仓比例和风控状态（每秒一次，变化时也发）；EnableStrategy、DisableStrategy（加载、卸载 .wasm） |
| recorder | 同上 | io-<venue> | 全部行情 |
| io-<venue> | `tokio::sync::mpsc`（有界） | core | NewOrder、Cancel、CancelAll、QueryOrder、SnapshotRequest |
| admin | 同上 | core | 状态快照、订单、成交、每日权益 |
| — | 原子变量 | 各线程 → admin | 心跳时间戳、计数器、延迟直方图 |

- 普通线程（core、strategy、recorder）用标准库的通道，阻塞在 `recv` 上；跑 tokio 的线程（io、admin）用 tokio 的通道。
- 生产方一律用 `try_send`，不阻塞。
- core 的消费顺序就是输入日志的顺序。core 用带超时的 `recv` 等消息，到点就产生一条 TimerTick，同样写进日志。
- **收件箱满**：发往 recorder 的消息丢弃并计数，录制落后不能影响交易。其余收件箱满了，说明消费方已经卡死：记日志，让进程直接退出，由 systemd 拉起后按 D6 恢复。

### 2.2 编码约定

- **消息**：定长的 `Copy` 结构体和 enum（`crates/core/src/msg.rs`），按值放进通道，不做序列化。只有 core 的输入日志落盘时编码（serde + postcard，长度前缀）；日志文件头记构建哈希，重放必须用同一个构建。
- **价格和数量**：链路上一律用 i64 定点数，每个标的的小数位（price_exp / qty_exp）写在 refdata 里。只有交给策略的 Bar 用 f64（只用来算信号），f64 和定点数的互转在 strategy 线程和 core 线程里做。
- **时间**：一律用 i64 纳秒（UTC）。行情消息同时带交易所时间 `exch_ts` 和本地收到时间 `recv_ts`。
- **标的**：`InstrumentId(u32)`，来自 refdata。每天启动时从交易所的 exchangeInfo 生成 `refdata.json`（包含 tick、lot、最小名义、合约乘数、费率），trader 和 risk-guard 读同一份。

## 3. 行情链路

**io-<venue> 的行情部分**：一家交易所一个线程，只发归一化后的消息。

- **只订阅 1m K 线**，更大周期由 sdk 在策略模块里从 1m 合成。历史数据也只需要存 1m。
- **只发已收盘的 K 线**（币安 kline 消息里 `x=true` 的那条）。策略永远只看已收盘的数据，这是回测和实盘口径一致的前提。
- **断线补数**：重连后先用 REST（币安是 `/fapi/v1/klines`）补齐断线期间缺的已收盘 K 线，按时间顺序发出，再切回实时；按 (instrument_id, open_time) 去重。下游看到的序列不能有洞，也不能有重复。
- **连接管理**：ping/pong 保活。币安单个连接 24 小时会被服务端断开，所以每 23 小时主动建好新连接、再切换过去。
- **陈旧检测**：给每个标的记最后更新时间。Bbo 超过 10 秒没更新，或者 K 线收盘后 5 秒还没到，就发 `MdStatus{stale}`；core 对陈旧的标的只允许减仓。
- **首发交易所**：币安 U 本位永续（kline_1m、bookTicker、markPrice@1s）。第二家是 Hyperliquid（WS 的 candle、bbo、activeAssetCtx，资金费按小时结算）。

**recorder**：收 io 线程发来的全部行情，每小时按交易所写一个 Parquet 文件（parquet crate）。有两个用途：研究机把它同步进数据湖；对齐测试要回放的就是这份录制（见 §7.3）。

## 4. 策略层

### 4.1 接口（LLM 只写这一层）

```rust
// crates/sdk —— LLM 只写实现 Strategy 的那一个文件
pub struct Spec {
    pub instruments: Vec<InstrumentId>,
    pub bar_minutes: u32,    // 1/5/15/60…，由 sdk 从 1m 合成
    pub warmup_bars: u32,    // 启动时先喂这么多根历史 K 线
}

impl Context {               // 只读视图；回测时是模拟时钟，实盘时是事件时间
    pub fn bars(&self, id: InstrumentId) -> &BarSeries;      // 已收盘 K 线，可按下标回看
    pub fn funding_rate(&self, id: InstrumentId) -> f64;
    pub fn position_weight(&self, id: InstrumentId) -> f64;  // 当前实际持仓占本策略资金的比例
    pub fn now_ns(&self) -> i64;
}

pub trait Strategy: Default {
    fn spec(&self) -> Spec;
    fn on_bar(&mut self, ctx: &Context, out: &mut Targets);  // 写入目标比例 [-1, 1]
}
```

- sdk 自带常用指标（EMA、SMA、ATR、RSI、布林带、滚动 z-score、滚动分位、相关性），全部是增量计算，LLM 写出来的策略通常不超过 100 行。
- sdk 同一份代码编译两次：本机版给宿主和单测用，wasm 版随策略一起编进模块。所以 K 线合成和指标在回测和实盘里也是同一份字节码。
- 数学函数统一走 `libm` crate（纯 Rust 实现），不用系统的 libm，本机单测和 wasm 的结果逐位一致。

### 4.2 宿主与模块的边界

```rust
// crates/sdk/src/abi.rs —— #[repr(C)] 布局，宿主和模块共用这一份定义
// 模块导出（由 export_strategy! 宏生成）
extern "C" fn qs_spec() -> u32;            // 返回 Spec（按 abi 布局编码）在线性内存里的地址
extern "C" fn qs_input(bytes: u32) -> u32; // 返回一块输入缓冲区的地址，宿主把输入写进去
extern "C" fn qs_on_bar(len: u32) -> u32;  // 输入：本分钟收盘的 1m K 线、资金费率、当前持仓比例、是否预热
                                           // 返回：Targets 在线性内存里的地址
extern "C" fn qs_panic_buf() -> u32;       // 返回 panic 信息缓冲区的地址
// 模块导入：无
```

- **两个 crate**：LLM 写的策略文件单独成一个 crate，开头固定加 `#![forbid(unsafe_code)]`，越界访问一定 panic。导出宏放在固定模板的外壳 crate 里（`strategies/template`），它依赖策略 crate 并调用 `export_strategy!(策略类型)`。编译用 `panic = "abort"`。
- **加载检查**：模块的导入表必须为空，否则拒绝加载。这个编译目标没有 WASI，标准库里取时间、读文件的接口运行时直接报错，正常不会产生导入；检查是为了挡住手写的 `extern` 块。
- **panic 信息**：sdk 装一个 panic hook，把报错原文写进模块里的固定缓冲区。trap 之后宿主直接读这块内存，评估器把原文反馈给模型。整个过程不需要任何导入。
- **限额**（D10）：每次调用给固定额度的 fuel，用完就 trap；线性内存上限 64MB。
- **确定性**：wasmtime 关掉 relaxed SIMD、打开 NaN 规范化，不开线程。Rust 默认不会把乘加合并成 FMA，数学函数来自编进模块的 `libm`。
- **trap 之后**：丢弃该策略的实例，策略切 REDUCE_ONLY 并告警；恢复只能人工，和熔断规则一致。
- 宿主代码放在 `crates/wasm-host`，backtest 和 trader 的 strategy 线程共用。

### 4.3 约束

- 策略拿不到系统时间、文件和网络：由 §4.2 的编译目标和加载检查保证。
- 策略只输出目标比例。资金额度、杠杆上限、挂在哪个子账户，都由 core 的配置决定。
- **一个 strategy 线程在每根 K 线收盘时依次调用全部实例**。启动时先从 recorder 的 Parquet（不够就走 REST）取历史 1m K 线喂完预热，再接实时数据。
- **策略输入日志**：每次调用 `qs_on_bar` 前，strategy 线程把写进 `qs_input` 的那段字节原样追加到日志文件（带 strategy_id 和 .wasm 的 sha256）。对齐测试（§7.3）靠它重放。
- TargetWeights 带 `bar_close_ts`。core 只认每个策略最新的一条，晚于一根 K 线周期才到的就丢弃并告警。

## 5. 交易链路

### 5.1 core 线程（事前风控 + OMS + 执行算法）

**确定性**：输入只有 TargetWeights、回报、行情（Bbo / FundingMark / MdStatus）、运维命令和 TimerTick，全部从收件箱来。每条输入按实际消费顺序追加到本地日志文件，拿这份日志离线重放可以逐条复现状态。

**目标仓位 → 订单**

```
target_qty = weight × 策略资金 × 杠杆上限 / 参考价   → 按 lot 取整
delta      = target_qty − 当前持仓 − 在途挂单净额
|delta 名义| < max(再平衡阈值(默认资金 0.5%), 最小名义)  → 不动
```

**执行算法（v1 只有两个）**

- `passive_then_cross`（默认）：在买一或卖一挂 post-only 限价单；每 20 秒没成交就撤掉，按新盘口重挂；到截止时间（默认 2 分钟）还没完成，剩下的部分用带保护价的 IOC 限价单吃掉（保护价 = 盘口 ± 价格带）。
- `immediate`：直接发带保护价的 IOC 限价单。止损和熔断平仓用这个。

**订单状态机**

```
PendingNew → New → PartiallyFilled → Filled
           ↘ Rejected        ↘ PendingCancel → Canceled
任何状态超时没有回报 → Unknown → 按 clOrdId 查单 → 回到正常状态
                               查不到 → 该交易所切 REDUCE_ONLY 并告警
```

- **clOrdId** = 策略 id + 进程启动秒数 + 自增序号。重启不会撞号，也不用持久化计数器。
- **持仓**：按成交回报实时更新。每 30 秒用交易所快照对账一次，有任何差异就把该子账户切成 HALTED 并告警，**不自动修正**。
- **重启恢复**：RECONCILING（撤掉子账户全部挂单 → 拉持仓和余额快照 → 建状态）→ REDUCE_ONLY（等到策略发出首个目标）→ ACTIVE。

### 5.2 io-<venue> 的下单部分

- **交易所 Key 只存在于 trader 和 risk-guard 两个进程**，配置文件权限 600。WASM 模块只能访问自己的线性内存，读不到宿主内存里的 Key。
- **币安**：优先用官方 `binance-connector-rust` 的 U 本位合约模块（`derivatives_trading_usds_futures`），覆盖不到的接口自己用 reqwest / tokio-tungstenite 补。签名是 HMAC-SHA256。
- **Hyperliquid**：签名流程是先把 action 做 msgpack，再算 keccak256，最后用 secp256k1 签名；签名用的是 API 钱包（能下单、不能提币）。签名直接用官方 `hyperliquid-rust-sdk` 的实现，再用官方 Python SDK 生成测试向量交叉核对（Rust SDK 2025-10 之后没再更新，见 §14）。
- **参考实现**：NautilusTrader 的 Rust 适配器（LGPL-3.0）只拿来对照断线处理、限频、订单状态映射这些细节，不引依赖。
- **限频**：按交易所的权重规则做令牌桶，超限就排队，不丢单。
- **回报**：私有 WS（币安是 listenKey 用户流，Hyperliquid 是 orderUpdates + userFills）归一化后送进 core 的收件箱；断线后按 clOrdId 补查订单状态。
- **死人开关**：定期续期交易所侧的「超时自动撤单」，trader 挂了交易所会自己撤单。各家对应的接口：币安 U 本位 countdownCancelAll、OKX cancel-all-after、Hyperliquid scheduleCancel、Bybit DCP。接入时逐家核对细节。

### 5.3 模拟盘

paper 子账户的下单命令由 io 线程交给 sim crate（和回测共用），按本线程收到的实时 Bbo 撮合，回报格式和实盘完全一样。模拟盘就是把整条实盘链路的最后一跳换成它。

## 6. 风控

### 6.1 四层

| 层 | 在哪 | 规则 | 触发后 |
|---|---|---|---|
| 1 事前（每笔单同步检查） | core 线程调用 risk crate 的纯函数 | 标的白名单；单笔最大名义和数量；价格带（限价偏离标记价超过 X%）；成交后的预计仓位不超过策略、标的、账户三级上限；杠杆上限；下单频率（策略级和交易所级）；行情陈旧时只许减仓；检查策略当前状态 | 拒单并计数；连续拒单 N 次，该策略切 REDUCE_ONLY |
| 2 实时（每个事件，或每秒一次） | core 线程 | 策略当日亏损；从峰值的回撤；账户保证金率和距强平的距离；对账差异；订单 Unknown 超时；策略 trap | 按严重程度切 REDUCE_ONLY、HALTED 或 FLATTEN |
| 3 独立守护 | risk-guard（独立进程，独立 Key，可交易不可提币，不经过 trader） | 直接查交易所：权益较当日开始时的跌幅；总敞口；持仓标的是否都在白名单内 | 绕过 trader 直接撤单、平仓并告警，用来防 trader 自身的 bug |
| 4 交易所侧 | 交易所配置 | 子账户隔离；Key 不开提币、绑定 IP；Hyperliquid 用 API 钱包；死人开关 | 被动生效 |

示例阈值（写在配置里，按策略单独覆盖）：策略当日亏损 3% 切 REDUCE_ONLY，回撤 10% 切 HALTED；账户当日亏损 5% 由 risk-guard 执行 FLATTEN。

### 6.2 熔断状态

```
ACTIVE → REDUCE_ONLY → HALTED（撤掉所有挂单，不开新单）→ FLATTEN（撤单并立即平仓）
```

- 作用范围有四级：策略、子账户、交易所、全局。一个订单同时落在几个范围里时，取最严的那个状态。
- **降级自动，恢复只能人工**（`qctl.sh resume`）。

## 7. 回测与模拟盘

### 7.1 backtest（单进程、单线程、确定性）

- 链接同一套 wasm-host、oms、risk、sim crate；通道换成内存事件队列，时钟换成模拟时钟。
- 数据来自 Parquet：1m K 线、资金费率，可选 bookTicker 采样。
- 命令行：`backtest --strategy x.wasm --data <dir> --from --to --capital --fee-mult --slip-mult --out result.json`
- 重放模式：`backtest --strategy x.wasm --replay <策略输入日志> --out targets.parquet`，不撮合，只把日志里的每次输入原样喂给模块，输出目标仓位（§7.3 第 2 项）。
- 输出：年化收益、夏普、索提诺、最大回撤、换手、手续费占比、按年和按月的拆分、交易笔数，权益曲线另存一份 Parquet。Python 侧用 polars 直接读。

### 7.2 成交模型（sim crate，回测和模拟盘共用）

- **主动单**：在下一根 1m K 线的开盘价上加减滑点（按标的流动性分档，默认 2–5 bps），收 taker 费。
- **挂单**：只有价格被穿过才算成交（买单要求 low 严格小于挂单价），收 maker 费。只有 K 线时，盘口近似取 close ± 半个价差。
- **资金费**：在交易所的结算时刻按持仓计费（币安 8 小时一次，Hyperliquid 每小时一次）。

### 7.3 对齐测试（最重要的验收）

模拟盘跑一天后做三项比对。前两项必须逐条一致，不过的话回测结果就不可信；第三项看偏差。

1. **行情一致**：recorder 录下的已收盘 1m K 线，和数据湖里同一天的数据（事后用 REST 下载）逐条一致。这保证回测喂进去的就是实盘看到的数据。
2. **策略一致**：用 `backtest --replay` 按策略输入日志（§4.3）重放同一个 .wasm，每根 K 线的目标仓位必须和 core 输入日志里的 TargetWeights 逐位一致。持仓比例直接取自日志，所以策略读不读 `position_weight` 都适用。
3. **成交偏差**：用同一天的数据跑完整回测，持仓由回测自己的成交模型决定，再和模拟盘比较订单、成交和盈亏。这里的差异只能来自成交模型；对不读 `position_weight` 的策略，两边的目标仓位仍应逐条一致。偏差阈值就是晋级门 5 用的那个。

只做第 3 项不够：读了 `position_weight` 的策略，持仓一旦因为成交模型不同而分叉，目标仓位也会跟着分叉，分不清是策略宿主出了错还是成交模型的正常差异。

## 8. LLM 研究闭环

- **OpenEvolve** 跑在研究机上。初始程序是一个种子策略 `.rs`，用 EVOLVE-BLOCK 标出允许 LLM 修改的区域。
- **evaluator.py**：把 LLM 改过的策略文件放进策略 crate，和外壳 crate 一起用 cargo 编译成 .wasm（sdk 预先编好；每个并行 worker 一个独立的 target 目录；编译设超时和内存上限，不需要 Docker），然后在训练段上做 walk-forward 回测，返回分数。编译错误、用了 unsafe、加载检查不通过、fuel 用完、panic 都记 0 分，并把编译器或 panic 的报错原文反馈给模型。
- **分数** = 各折样本内夏普的下分位数（不用均值）− 换手惩罚 − 代码复杂度惩罚；交易笔数低于下限的直接 0 分。
- **锁箱数据**：最近 6 个月的数据循环里永远看不到，而且这段必须落在所用模型的训练截止日之后（LLM 见过截止日之前的行情）。
- **晋级门**（在循环之外跑批处理；除最后一步人工批准外，全部自动）：
  1. CANDIDATE：循环分数过线就入库，存代码、哈希、参数和指标。
  2. 稳健性：手续费和滑点都乘 2 后收益仍为正；参数各自扰动 ±20% 不崩；去掉最赚钱的 5% 交易后仍为正。
  3. 锁箱：锁箱段夏普不低于阈值，并按候选总数做 deflated Sharpe 修正。
  4. 去重：与已上线和已入选策略的日收益相关系数低于 0.7。
  5. PAPER：模拟盘至少跑 2 周，和同期回测的偏差在阈值内。
  6. 人工批准 → LIVE_SMALL（小资金）→ 观察一段时间 → LIVE。
- **产物**：.wasm 与平台无关，研究机本机编译即可；registry 存 .wasm 和 sha256。

## 9. 监控与运维

- 各线程每秒更新自己的心跳时间戳和计数器（原子变量）。admin 线程在 `/metrics` 按 Prometheus 文本格式输出，几十行代码，不引指标库。
- **systemd watchdog**：admin 只在所有线程的心跳都新鲜时才喂 watchdog（`WatchdogSec=10`）。任一线程卡死，systemd 会杀掉并重启 trader，按 D6 恢复。
- **Grafana** 做看板，告警用 Grafana 自带的告警功能直接推 Telegram，不自己写告警代码。
- **必须告警的情况**：任一线程心跳停止超过 5 秒；trader 或 risk-guard 重启；行情陈旧；对账出现差异；熔断状态变化；策略 trap；拒单率超阈值；出现 Unknown 订单；交易所连接重连；权益跌幅超阈值。
- **延迟**：记录行情 `recv_ts` 到订单发出之间的耗时直方图，即使是中低频也要量，作为以后优化的基线。
- **落库**：admin 线程把订单、成交和每日权益批量写进 Postgres，供 Grafana 展示，也供研究侧比对实盘和回测。写失败只告警、不阻塞交易；这些数据在 core 的输入日志和交易所都有，可以重灌。
- **运维命令**：`deploy/qctl.sh halt|reduce-only|flatten|resume --scope strategy:<id>|account:<id>|venue:<venue>|all`，内部就是一条发往 `127.0.0.1` 的 `curl -X POST .../cmd`，登录交易机执行。
- **日志**：tracing + tracing-appender（非阻塞写文件），一个进程一个文件，每行带线程名。

## 10. 技术选型

| 用途 | 选择 |
|---|---|
| 语言 / 构建 | Rust（stable）、cargo workspace、`cargo test` |
| 线程间通信 | 普通线程用 `std::sync::mpsc::sync_channel`；tokio 线程用 `tokio::sync::mpsc` |
| 策略沙箱 | wasmtime crate；策略编译目标 `wasm32-unknown-unknown`，`panic = "abort"` |
| 异步 IO / HTTP / WebSocket | tokio、reqwest、tokio-tungstenite；TLS 用 rustls，不依赖系统 OpenSSL；admin HTTP 用 axum |
| 交易所 SDK | 币安 `binance-connector-rust`（U 本位合约模块）；Hyperliquid `hyperliquid-rust-sdk`（签名） |
| JSON | serde + serde_json |
| 签名 | hmac + sha2（币安）；Hyperliquid 用官方 SDK 里的实现 |
| 行情与研究数据 | arrow / parquet crate；Python 侧 polars |
| 输入日志编码 | serde + postcard |
| 日志 / 指标 | tracing + tracing-appender；`/metrics` 手写 Prometheus 文本格式 |
| 存储 | Postgres（registry、成交记录），客户端用 tokio-postgres |
| 研究侧 | Python：OpenEvolve、polars、数据下载脚本 |
| 部署 | Linux（AWS 东京），trader 和 risk-guard 各一个二进制；systemd 管理（`Restart=always`，trader 用 sd-notify crate 喂 watchdog） |

## 11. 目录结构

```
web3-quant/
  Cargo.toml       cargo workspace
  crates/
    core/          时钟接口、定点数、refdata、InstrumentId、消息类型
    md/            行情归一化、补数、去重、陈旧检测（与线程无关）
    sdk/           策略 trait + 指标库 + K 线合成 + abi（本机和 wasm 各编一次）
    wasm-host/     wasmtime 宿主：加载检查、限额、调用 qs_on_bar、读 panic 信息
    oms/           目标仓位→订单、订单状态机、持仓（纯函数 + 显式状态）
    risk/          事前检查、实时规则、熔断状态（纯函数）
    sim/           成交模型
    venues/        binance/ hyperliquid/：在官方 SDK 上补限频、重连、归一化
  apps/
    trader/        线程装配：io、strategy、core、recorder、admin
    backtest/
    risk-guard/
  strategies/
    template/      固定的外壳 crate（export_strategy!）
    seed/          种子策略（LLM 只改这里的那一个文件）
  research/        Python：数据下载、OpenEvolve 评估器、晋级流水线、registry 读写
  deploy/          systemd unit、Grafana 看板、qctl.sh、build_strategy.sh
  docs/ARCHITECTURE.md
```

## 12. 分阶段计划

| 阶段 | 内容 | 完成标准 |
|---|---|---|
| P0 数据 + 回测 | core、sdk、wasm-host、sim、oms、risk（事前部分）、backtest、strategies/template；Python 下载币安永续 1m K 线和资金费率；手写一个种子策略 | 同样的输入跑两次，结果逐字节一致；同一个 .wasm 在 Mac 和 Linux 上回测，结果逐字节一致；手算的小样例对得上 |
| P1 LLM 闭环 | OpenEvolve 评估器（含 cargo 编译流程）、registry、晋级门 1–4 | 无人值守连续跑 72 小时，候选持续入库，单个候选出错不中断循环 |
| P2 模拟盘链路 | trader（io-binance 的行情部分和 paper 撮合、strategy、core、recorder、admin）、Grafana、qctl.sh | 对齐测试通过；拔网线、杀进程、交易所断连三类演练都能自动恢复；策略 trap 或 fuel 用完时只有该策略降级，其余照常 |
| P3 小资金实盘 | io-binance 的下单部分、risk-guard、死人开关、晋级门 5–6 | 每条风控规则都有演练记录；对账连续 7 天零差异 |
| P4 扩展 | Hyperliquid，再加 OKX / Bybit；TWAP；跨策略轧差；跨机拆分与热备（见 §13） | 按需求来 |

P1 做完 LLM 就能开始 7×24 跑，后面搭实盘链路的同时研究一直不停。

## 13. 暂不做（以及什么时候加）

- **多进程、跨机传输**：等要跨机部署（比如不同地区各放一个交易所网关）或做热备时，再把对应线程拆成进程并选传输（Aeron 可以通过它的 C 客户端接进 Rust，也可以用更简单的 TCP）。业务库与线程、传输无关，拆分只改 apps/trader 的装配代码。
- **忙等、绑核、内核旁路**：等实测的延迟直方图证明延迟确实是瓶颈时，再把 core 的收件箱换成每个生产方一条 SPSC 环形队列，加忙等和绑核。
- **多个 strategy 线程**：等实测从 K 线收盘到全部 TargetWeights 发出的耗时明显变长时再加，按策略分到多个线程。
- **backtest 的 Python 绑定**：等需要在 notebook 里直接调用回测时，再用 PyO3 + maturin 加；在那之前走命令行和 Parquet 文件。
- **跨策略轧差、虚拟持仓**：等子账户数量不够用，或者手续费成为主要成本时再做。
- **订单簿级回测**：等出现依赖盘口微观结构的策略时再做（那时已经不是中低频了）。
- **链上 DEX 现货（Uniswap 等）**：需要单独的链上网关，处理 RPC、gas 和 MEV 保护，等永续这条线稳定之后再做。
- **自建时序库（QuestDB 等）**：等要存逐笔成交、订单簿或链上数据时再加，现在 Parquet 够用。
- **Telegram 指令机器人**：v1 用 qctl.sh 加 Grafana 告警就够了。

## 14. 待定

| 项 | 默认做法 |
|---|---|
| 首发交易所 | 币安 U 本位永续，第二家 Hyperliquid |
| 研究机放在哪 | 先用本机 Mac 跑 OpenEvolve 和 cargo 编译（.wasm 不用交叉编译） |
| 起步资金规模 | 小资金，执行算法只用 passive_then_cross |
| WASM 相对原生的性能损耗 | 预期 K 线级策略可以忽略；P0 用种子策略分别跑原生版和 .wasm，实测回测耗时 |
| 每个候选的编译耗时 | 预计几秒；P0 实测。太慢就跳过 cargo，直接调 rustc 并链接预编译好的 sdk |
| `hyperliquid-rust-sdk` 的维护状态 | 2025-10 之后没再更新。P4 接入时先核对签名和接口是否仍和官方文档一致；对不上就按 Python SDK 自己实现签名 |

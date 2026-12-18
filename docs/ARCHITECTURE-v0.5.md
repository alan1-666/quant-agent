# web3-quant 架构设计 v0.5

> 版本记录：v0.1（2026-11-28）多进程 + Aeron，C++；v0.2（11-29）单进程多线程 + WASM 策略沙箱，C++；v0.3（11-30）语言改为 Rust + Python；v0.4（12-01）交易进程改回 C++，策略仍用 Rust，新增性能与延迟实测（§10）；12-01 修订：C++ 端不再读写 Parquet，改用记录文件和列文件（§2.2），监控补上 Prometheus；研究机从 P1 起改成同一 VPC 里的云主机（§1）；v0.5（12-14）项目定位改为「LLM 投研 agent」为主、C++ 低延迟交易链路为辅，研究闭环补上可观测、成本控制、策略说明和衰减下线（§8），技术方案不变。旧版原文在 `docs/ARCHITECTURE-v0.1.md` 到 `docs/ARCHITECTURE-v0.4.md`。
>
> 目标：LLM 7×24 不断产出中低频策略，经自动筛选后由实盘链路（行情、策略、风控、交易、监控）执行。项目同时是求职作品：主线是金融交易方向的 AI agent（自治投研：生成、验证、上线、监控），辅线是 C++ 低延迟交易系统。

## 相对 v0.4 的变化（v0.5）

**定位**：懂交易业务的 AI agent 工程师。主要目标岗位是杭州的金融科技公司（智能投研、智能投顾、交易 agent），量化平台开发是第二选择。工作项目（交易执行 agent）负责证明「上过生产、碰过真钱」；这个项目补上工作项目里没有的那一半：研究和验证。两者合起来就是「研究 → 验证 → 执行」的完整链路。

| 项 | v0.4 | v0.5 |
|---|---|---|
| 主线 | C++ 低延迟交易进程 | LLM 投研 agent（§8），交易进程保留，C++ 和低延迟练习照做 |
| 研究闭环 | 只有生成、评估和晋级门 | 加上可观测（每个候选的模型、token、成本、耗时、失败原因）、每日预算上限、入选策略的说明文档、上线后的衰减监控和自动降级（§8） |
| 晋级门 | 稳健性、锁箱、去重 | 加一条「近期表现不能明显差于全样本」（§8 门 2） |
| 分工 | 面试会问的 C++ 由用户亲手写 | 代码全部由 Claude 写；用户负责业务决策、验收，并且要能讲清每个模块的业务逻辑和实现（见 `docs/DEVELOPMENT.md`） |

线程、消息、交易链路、风控、回测、部署、技术选型都不变。

## 相对 v0.3 的变化（v0.4，保留作记录）

| 项 | v0.3 | v0.4 |
|---|---|---|
| 交易进程、回测、risk-guard 和底下的库 | Rust，cargo workspace | C++20，CMake + vcpkg |
| 策略 | Rust，编译成 `wasm32-unknown-unknown` | 不变 |
| 宿主与模块的边界 | sdk crate 里定义一次，宿主和模块共用 | 仍只在 Rust sdk 的 `abi.rs` 里定义；cbindgen 生成 `abi.h` 给 C++ 宿主，两边用同一组数字断言大小和偏移；Spec 带 `abi_version` |
| 线程间通信 | 每个线程一个有界通道作收件箱，阻塞等待 | 每对生产方 / 消费方一条自己写的 SPSC 环形队列，空闲时退避；发给 io 线程用 `asio::post` |
| 交易所接入 | 官方 Rust SDK 打底 | 全部自己写：REST、WS、签名、限频；签名用官方 Python SDK 生成的测试向量核对 |
| 内存安全 | 靠 Rust 编译器 | CI 跑 ASan + UBSan、TSan 两套构建；行情和回报解析器做 fuzz |
| 性能与延迟 | 只记一个延迟直方图 | 新增 §10：系统需要的三项实测，加一组默认关闭的练习项 |
| 决策 | D1–D11 | 改 D9、D11，新增 D12 |

不变的部分：线程划分、风控、OMS、执行算法、成交模型、对齐测试、LLM 闭环与晋级门、阶段划分。

为什么改：v0.3 选 Rust 只考虑了系统本身。现在多了一个目标：借这个项目练出 C++ 低延迟交易系统工程师的岗位能力。这类岗位卡 C++ 年限，面试也细问 C++ 本身，Rust 项目在筛选时不算 C++ 经验。岗位要的行情接入、订单管理、风控、仓位、监控、故障恢复，正好都在交易进程里，所以交易进程改回 C++。策略和宿主之间只隔着 WASM 边界，宿主换语言不影响策略；LLM 写的代码用 Rust 更安全（越界会 panic 并变成 trap，不会悄悄读到线性内存里的别的数据），这个理由还在，所以策略不动。代价有两个：没有官方 C++ SDK，交易所接入要自己写，这本身是岗位的加分项；内存安全改靠 sanitizer 和 fuzz。中低频系统本身用不上低延迟，所以新增 §10，把性能工作分成系统需要的和练习用的两类，练习项默认关闭，不影响交易。

## 0. 已定决策

| # | 决策 | 理由 |
|---|---|---|
| D1 | **LLM 只在研究机上，不进下单链路** | LLM 负责写策略、跑回测；实盘只跑通过晋级门的产物，行为可复现、可回测 |
| D2 | **策略只输出目标仓位比例 [-1, 1]，不直接下单** | 仓位大小、下单、风控都在 core 统一做；LLM 写的代码碰不到资金规模 |
| D3 | **策略用 Rust 写，编译成 `wasm32-unknown-unknown` 的 .wasm；回测、模拟盘、实盘都用 wasmtime 加载同一个 .wasm** | 三处是同一份字节码，用哈希校验。浮点运算和数学函数（`libm` crate）都在模块里，换机器结果也逐位一致 |
| D4 | **业务逻辑做成与线程、传输无关的库** | trader 用进程内队列把库装配起来；backtest 用内存事件队列和模拟时钟装配同一套库，单线程、确定性地运行。以后跨机拆进程只改装配代码 |
| D5 | **core 线程是单写者确定性状态机** | 输入全部来自队列，时间也取自消息；按实际消费顺序把输入写进日志，就能逐条重放复现任何事故 |
| D6 | **交易所是持仓和订单的唯一真相** | 重启时先撤掉全部挂单，再拉快照重建状态，不持久化订单状态 |
| D7 | **v1 每个实盘策略独占一个子账户，不做跨策略轧差** | 风险隔离和盈亏归属都最简单；策略多到子账户不够用时再做虚拟持仓和轧差 |
| D8 | **v1 是单进程多线程的 trader，加一个独立的 risk-guard 进程；不用 Aeron，也不用消息中间件** | LLM 代码已由 WASM 沙箱隔离。自己的代码崩溃时靠 systemd 秒级拉起、D6 对账和交易所死人开关兜底 |
| D9 | **线程空闲时退避等待（自旋 → 让出 → 睡眠），默认不忙等、不绑核** | 中低频下延迟不是瓶颈，交易机也只有几个核。热路径仍按低延迟的规矩写（预分配、定点数、单写者、SPSC），这样 §10 实测时只改配置就能换成忙等加绑核 |
| D10 | **WASM 每次调用限 fuel、限内存，回测和实盘用同一组上限** | 用 fuel 计量而不用墙钟超时：同样的输入在任何机器上，要么都超限，要么都不超，对齐测试不受机器负载影响 |
| D11 | **交易进程、回测、risk-guard 和底下的库用 C++20；策略用 Rust；Python 只用在研究闭环、数据下载和运维脚本上，不进交易进程** | 见上面「为什么改」 |
| D12 | **性能和延迟先量再改；练习项和系统需求分开，练习项默认关闭、不进交易决策** | 每项优化都要有前后的数字（基准或直方图），记在 `docs/perf/`。练习项是为了岗位能力，不能让中低频主线变复杂或变脆 |

## 1. 部署形态

```
开发机（本机 Mac）：写代码、跑单测、手动回测；不跑 7×24 的循环

研究机（P1 起，AWS 东京云主机，Linux x86-64；只有 LLM 的 API Key，没有任何交易所 Key）
  llm-loop (OpenEvolve，Python) ──▶ cargo 编译成 .wasm ──▶ backtest CLI（C++）──▶ 打分，反馈给模型
  晋级流水线（Python）──▶ registry (Postgres)：代码、.wasm、sha256、指标、阶段
  数据湖：Parquet，以及转出来给 backtest 用的列文件
        │
        │  同一 VPC 内网；安全组只放行「交易机 → 研究机」这一个方向，研究机连不到交易机
        │  交易机只拉 APPROVED 状态的 .wasm，校验哈希后加载
        ▼
交易机（Linux，AWS 东京，靠近 Binance / OKX / Bybit / Hyperliquid）
  trader（C++ 单进程，systemd 管理，带 watchdog）
    io-<venue>  每家交易所一个 Asio 线程：行情 WS 和 REST 补数；下单、签名、限频、私有回报流
    strategy    一个线程跑全部 N 个 WASM 策略实例：已收盘 1m K 线 → TargetWeights
    core        单写者线程：事前风控 + OMS + 执行算法，输入写日志
    recorder    归一化行情和原始帧各写一份记录文件
    admin       Asio 线程，只监听 127.0.0.1 的 HTTP：/metrics、/state、/cmd；订单、成交、权益写 Postgres；喂 systemd watchdog
  risk-guard    C++ 独立进程，独立 Key，直连交易所
  prometheus + grafana  抓 trader 的 /metrics，出看板和告警；只监听 127.0.0.1
```

- **研究机为什么单独一台**：OpenEvolve 循环要 7×24 无人值守，Mac 会睡眠、断网、被带走，并行回测还会抢开发用的 CPU；registry 放在家里 NAT 后面，交易机也连不过去。和交易机合并也不行：循环会把 CPU 吃满，影响交易，而且违背 Key 隔离（D1）。研究机和交易机同为 x86-64 Linux，§10 的回测吞吐直接在研究机上测。
- **研究机的成本**：循环能断点续跑，可以用 Spot 实例，暂停研究时关机。主要花费预计是 LLM API 调用。
- **数据流向**：都由交易机发起。交易机用只读账号从 registry 拉 APPROVED 的 .wasm；recorder 的记录文件每小时由交易机推到研究机，再转成 Parquet 进数据湖。研究机上的 LLM 生成代码碰不到装着交易所 Key 的机器。

实盘和模拟盘的唯一区别：子账户配置里的 `mode = live | paper`。io 线程对 paper 子账户不调交易所的下单接口，改由 sim 库按本线程手上的实时 Bbo 撮合，回报走同一条队列回到 core。

## 2. 线程与消息

### 2.1 队列

| 方向 | 机制 | 内容 |
|---|---|---|
| io-<venue> → core | SPSC | 行情：Bbo、FundingMark、MdStatus；回报：Ack、Reject、Fill、Canceled、OrderStatus、AccountSnapshot |
| io-<venue> → strategy | SPSC | 已收盘的 1m Kline、FundingMark |
| io-<venue> → recorder | SPSC；原始帧走 SPSC 字节环 | 归一化后的全部行情；原始帧 |
| strategy → core | SPSC | TargetWeights{strategy_id, bar_close_ts, [instrument_id, weight]} |
| core → strategy | SPSC | 每个策略的持仓比例和风控状态（每秒一次，变化时也发） |
| core → io-<venue> | `asio::post` | NewOrder、Cancel、CancelAll、QueryOrder、SnapshotRequest |
| core → admin | SPSC | 状态快照、订单、成交、每日权益 |
| admin → core | SPSC | Halt、ReduceOnly、Flatten、Resume、EnableStrategy、DisableStrategy |
| admin → strategy | SPSC | EnableStrategy、DisableStrategy（加载、卸载 .wasm） |
| 各线程 → admin | 原子变量 | 心跳时间戳、计数器、延迟直方图 |

- **SPSC 队列**：每对「生产方 → 消费方」一条 `spsc_ring<T, N>`，自己写，放在 `libs/core`。容量是 2 的幂，预先分配；头、尾索引各占一条缓存行，避免伪共享；生产方用 release 写尾，消费方用 acquire 读尾。
- **原始帧**：长度不定，走一条变长记录的 SPSC 字节环，每条记录是长度、`recv_ts` 加原始字节。
- **等待**：core、strategy、recorder 轮流读自己的几条输入队列，都空时按等待策略空闲。默认退避：先自旋若干次，再 `yield`，再 `nanosleep`，睡眠时长逐次翻倍，上限 1ms。这和 Aeron 的 BackoffIdleStrategy 是同一个思路。配置 `idle_strategy = busy_spin` 加 `cpu = N` 换成忙等加绑核，只用于 §10 的实测。
- **定时**：core 每轮循环看一次时钟，到点就生成一条 TimerTick，和其他输入一样写进日志。core 的消费顺序就是输入日志的顺序。
- **io 和 admin**：io 线程本来就阻塞在 Asio 的 epoll 上，发给它的命令用 `asio::post` 投递（线程安全，会唤醒 epoll），不另外轮询。admin 线程用 Asio 定时器每 10ms 读一次自己的队列。
- **队列满**：发往 recorder 的消息丢弃并计数，录制落后不能影响交易。其余队列满了，说明消费方已经卡死：记日志，让进程直接退出，由 systemd 拉起后按 D6 恢复。

### 2.2 编码约定

- **消息**：定长、可平凡复制的结构体（`libs/core/msg.hpp`，用 `static_assert(std::is_trivially_copyable_v<T>)` 卡住），按值放进队列，不做序列化。字段手工排好，不留隐式填充。只有 core 的输入日志落盘时，把结构体字节原样写出（长度前缀加消息类型）；日志文件头记构建哈希，重放必须用同一个构建。
- **价格和数量**：链路上一律用 int64 定点数，每个标的的小数位（price_exp / qty_exp）写在 refdata 里。只有交给策略的 Bar 用 double（只用来算信号），double 和定点数的互转在 strategy 线程和 core 线程里做。
- **浮点**：编译选项固定 `-ffp-contract=off`，不开 `-ffast-math`。Clang 默认会把乘加合并成 FMA，arm64 的 Mac 会合并、x86-64 的 Linux 默认不会，同一段宿主代码的结果就可能不同。宿主里的浮点运算只有 double 和定点数的互转，加上这两条，两边逐位一致。
- **时间**：一律用 int64 纳秒（UTC）。行情消息同时带交易所时间 `exch_ts` 和本地收到时间 `recv_ts`。§10 的延迟打点另用单调时钟。
- **文件格式**：C++ 端只认两种自己定义的格式，Parquet 只留在 Python 侧。
  - **记录文件**：recorder 写，每小时每家交易所一个。文件头是魔数、格式版本、构建哈希，后面把定长消息结构体原样追加；原始帧那份每条是长度、`recv_ts` 加原始字节。C++ 只追加写和顺序读。
  - **列文件**：backtest 的输入和输出。一个数据集一个目录，每列一个定长小端数组文件（int64 或 double），再加一个 `meta.json` 写列名、类型、行数。C++ 用 mmap 读，不拷贝；Python 用 `numpy.memmap` 读写。
  - **转换**：都由 Python 做。数据湖里的 Parquet 转成列文件给 backtest；记录文件转成 Parquet 进数据湖。这样 C++ 端不依赖 Arrow。
- **标的**：`instrument_id` 是 uint32，来自 refdata。每天启动时从交易所的 exchangeInfo 生成 `refdata.json`（包含 tick、lot、最小名义、合约乘数、费率），trader 和 risk-guard 读同一份。

## 3. 行情链路

**io-<venue> 的行情部分**：一家交易所一个线程，只发归一化后的消息。

- **只订阅 1m K 线**，更大周期由 sdk 在策略模块里从 1m 合成。历史数据也只需要存 1m。
- **只发已收盘的 K 线**（币安 kline 消息里 `x=true` 的那条）。策略永远只看已收盘的数据，这是回测和实盘口径一致的前提。
- **断线补数**：重连后先用 REST（币安是 `/fapi/v1/klines`）补齐断线期间缺的已收盘 K 线，按时间顺序发出，再切回实时；按 (instrument_id, open_time) 去重。下游看到的序列不能有洞，也不能有重复。
- **连接管理**：ping/pong 保活。币安单个连接 24 小时会被服务端断开，所以每 23 小时主动建好新连接、再切换过去。
- **陈旧检测**：给每个标的记最后更新时间。Bbo 超过 10 秒没更新，或者 K 线收盘后 5 秒还没到，就发 `MdStatus{stale}`；core 对陈旧的标的只允许减仓。
- **首发交易所**：币安 U 本位永续（kline_1m、bookTicker、markPrice@1s）。第二家是 Hyperliquid（WS 的 candle、bbo、activeAssetCtx，资金费按小时结算）。
- **L2 深度**：练习项，默认不订阅，见 §10.2 的 X3。

**recorder**：收 io 线程发来的全部归一化行情，每小时按交易所写一个记录文件（§2.2）。有两个用途：研究机把它同步过去，由 Python 转成 Parquet 进数据湖；对齐测试要回放的就是这份录制（见 §7.3）。原始帧另写一份记录文件，同样按小时滚动，给 §10.1 的回放压测和线上排查用。

## 4. 策略层

### 4.1 接口（LLM 只写这一层）

```rust
// sdk —— LLM 只写实现 Strategy 的那一个文件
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
- sdk 的本机版只给策略单测用（`cargo test`），wasm 版随策略一起编进模块，所以 K 线合成和指标在回测和实盘里是同一份字节码。C++ 宿主不链接 sdk，只认 §4.2 的 ABI。
- 数学函数统一走 `libm` crate（纯 Rust 实现），不用系统的 libm，本机单测和 wasm 的结果逐位一致。

### 4.2 宿主与模块的边界

```rust
// sdk/src/abi.rs —— #[repr(C)] 布局；ABI 只在这里定义
// 模块导出（由 export_strategy! 宏生成）
extern "C" fn qs_spec() -> u32;            // 返回 Spec（按 abi 布局编码，带 abi_version）在线性内存里的地址
extern "C" fn qs_input(bytes: u32) -> u32; // 返回一块输入缓冲区的地址，宿主把输入写进去
extern "C" fn qs_on_bar(len: u32) -> u32;  // 输入：本分钟收盘的 1m K 线、资金费率、当前持仓比例、是否预热
                                           // 返回：Targets 在线性内存里的地址
extern "C" fn qs_panic_buf() -> u32;       // 返回 panic 信息缓冲区的地址
// 模块导入：无
```

```cpp
// libs/wasm/abi.h —— cbindgen 从 abi.rs 生成，提交进仓库；CI 重新生成并比对，不一致就失败
```

- **两个 crate**：LLM 写的策略文件单独成一个 crate，开头固定加 `#![forbid(unsafe_code)]`，越界访问一定 panic。导出宏放在固定模板的外壳 crate 里（`strategies/template`），它依赖策略 crate 并调用 `export_strategy!(策略类型)`。编译用 `panic = "abort"`。
- **ABI 核对**：两边各写一组大小和字段偏移的断言，Rust 用 const 断言，C++ 用 `static_assert`，数字相同。改 ABI 必须两边一起改，并升 `abi_version`。
- **加载检查**：模块的导入表必须为空，`qs_spec` 里的 `abi_version` 必须和宿主一致，否则拒绝加载。这个编译目标没有 WASI，标准库里取时间、读文件的接口运行时直接报错，正常不会产生导入；检查是为了挡住手写的 `extern` 块。
- **panic 信息**：sdk 装一个 panic hook，把报错原文写进模块里的固定缓冲区。trap 之后宿主直接读这块内存，评估器把原文反馈给模型。整个过程不需要任何导入。
- **限额**（D10）：每次调用给固定额度的 fuel，用完就 trap；线性内存上限 64MB。
- **确定性**：wasmtime 关掉 relaxed SIMD、打开 NaN 规范化，不开线程。Rust 默认不会把乘加合并成 FMA，数学函数来自编进模块的 `libm`。
- **trap 之后**：丢弃该策略的实例，策略切 REDUCE_ONLY 并告警；恢复只能人工，和熔断规则一致。
- 宿主代码放在 `libs/wasm`，用 wasmtime 官方 C API 的预编译包和它自带的 C++ 头文件 `wasmtime.hh`，backtest 和 trader 的 strategy 线程共用。

### 4.3 约束

- 策略拿不到系统时间、文件和网络：由 §4.2 的编译目标和加载检查保证。
- 策略只输出目标比例。资金额度、杠杆上限、挂在哪个子账户，都由 core 的配置决定。
- **一个 strategy 线程在每根 K 线收盘时依次调用全部实例**。启动时先从 recorder 的记录文件（不够就走 REST）取历史 1m K 线喂完预热，再接实时数据。
- **策略输入日志**：每次调用 `qs_on_bar` 前，strategy 线程把写进 `qs_input` 的那段字节原样追加到日志文件（带 strategy_id 和 .wasm 的 sha256）。对齐测试（§7.3）靠它重放。
- TargetWeights 带 `bar_close_ts`。core 只认每个策略最新的一条，晚于一根 K 线周期才到的就丢弃并告警。

## 5. 交易链路

### 5.1 core 线程（事前风控 + OMS + 执行算法）

**确定性**：输入只有 TargetWeights、回报、行情（Bbo / FundingMark / MdStatus）、运维命令和 TimerTick，全部从队列来。每条输入按实际消费顺序追加到本地日志文件，拿这份日志离线重放可以逐条复现状态。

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
- **币安**：全部自己写。REST 用长连接（keep-alive），签名是 HMAC-SHA256（OpenSSL）；行情 WS；用户数据流（listenKey）。下单默认走 REST。U 本位合约的 WebSocket API 也能下单（`order.place`，地址 `wss://ws-fapi.binance.com/ws-fapi/v1`），作为 §10.2 的 X6 和 REST 对比往返时间。
- **Hyperliquid**：签名流程是先把 action 做 msgpack，再算 keccak256，最后用 secp256k1 签名；签名用的是 API 钱包（能下单、不能提币）。实现照官方 Python SDK 移植，并用 Python SDK 生成测试向量做单测。
- **参考实现**：各家官方 SDK 和 NautilusTrader 的适配器只拿来对照断线处理、限频、订单状态映射这些细节，不引依赖。
- **限频**：按交易所的权重规则做令牌桶，超限就排队，不丢单。
- **回报**：私有 WS（币安是 listenKey 用户流，Hyperliquid 是 orderUpdates + userFills）归一化后送进 core 的队列；断线后按 clOrdId 补查订单状态。
- **死人开关**：定期续期交易所侧的「超时自动撤单」，trader 挂了交易所会自己撤单。各家对应的接口：币安 U 本位 countdownCancelAll、OKX cancel-all-after、Hyperliquid scheduleCancel、Bybit DCP。接入时逐家核对细节。

### 5.3 模拟盘

paper 子账户的下单命令由 io 线程交给 sim 库（和回测共用），按本线程收到的实时 Bbo 撮合，回报格式和实盘完全一样。模拟盘就是把整条实盘链路的最后一跳换成它。

## 6. 风控

### 6.1 四层

| 层 | 在哪 | 规则 | 触发后 |
|---|---|---|---|
| 1 事前（每笔单同步检查） | core 线程调用 risk 库的纯函数 | 标的白名单；单笔最大名义和数量；价格带（限价偏离标记价超过 X%）；成交后的预计仓位不超过策略、标的、账户三级上限；杠杆上限；下单频率（策略级和交易所级）；行情陈旧时只许减仓；检查策略当前状态 | 拒单并计数；连续拒单 N 次，该策略切 REDUCE_ONLY |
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

- 链接同一套 `libs/wasm`、oms、risk、sim；队列换成内存事件队列，时钟换成模拟时钟。
- 数据来自列文件（由 Python 从数据湖的 Parquet 转出）：1m K 线、资金费率，可选 bookTicker 采样。mmap 读入，不拷贝。
- 命令行：`backtest --strategy x.wasm --data <dir> --from --to --capital --fee-mult --slip-mult --out result.json`
- 重放模式：`backtest --strategy x.wasm --replay <策略输入日志> --out <目录>`（列文件），不撮合，只把日志里的每次输入原样喂给模块，输出目标仓位（§7.3 第 2 项）。
- 输出：年化收益、夏普、索提诺、最大回撤、换手、手续费占比、按年和按月的拆分、交易笔数，权益曲线另存一份列文件。Python 侧用 `numpy.memmap` 读进 polars。

### 7.2 成交模型（sim 库，回测和模拟盘共用）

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
- **evaluator.py**：把 LLM 改过的策略文件放进策略 crate，和外壳 crate 一起用 cargo 编译成 .wasm（sdk 预先编好；每个并行 worker 一个独立的 target 目录；编译设超时和内存上限，不需要 Docker），然后调 C++ 的 backtest 在训练段上做 walk-forward 回测，返回分数。编译错误、用了 unsafe、加载检查不通过、fuel 用完、panic 都记 0 分，并把编译器或 panic 的报错原文反馈给模型。
- **分数** = 各折样本内夏普的下分位数（不用均值）− 换手惩罚 − 代码复杂度惩罚；交易笔数低于下限的直接 0 分。
- **锁箱数据**：最近 6 个月的数据循环里永远看不到，而且这段必须落在所用模型的训练截止日之后（LLM 见过截止日之前的行情）。
- **晋级门**（在循环之外跑批处理；除最后一步人工批准外，全部自动）：
  1. CANDIDATE：循环分数过线就入库，存代码、哈希、参数和指标。
  2. 稳健性：手续费和滑点都乘 2 后收益仍为正；参数各自扰动 ±20% 不崩；去掉最赚钱的 5% 交易后仍为正；训练段最后一年的夏普不低于整段夏普的一半（市场会变，近期表现比远期重要）。
  3. 锁箱：锁箱段夏普不低于阈值，并按候选总数做 deflated Sharpe 修正。
  4. 去重：与已上线和已入选策略的日收益相关系数低于 0.7。
  5. PAPER：模拟盘至少跑 2 周，和同期回测的偏差在阈值内。
  6. 人工批准 → LIVE_SMALL（小资金）→ 观察一段时间 → LIVE。
- **产物**：.wasm 与平台无关，研究机上编译即可；registry 存 .wasm 和 sha256，交易机经内网拉取。
- **可观测**（v0.5 新增）：registry 里每个候选再记模型名、提示词版本、token 数、费用、编译和回测耗时、失败类别（编译错、unsafe、trap、fuel、低分）。Grafana 加一页研究看板：每小时候选数、各失败类别占比、每个入选候选的平均成本、各晋级门的通过率。
- **成本控制**（v0.5 新增）：LLM 费用按日设上限，写在研究机的配置里；到了上限循环暂停到第二天，并发 Telegram 通知。
- **策略说明**（v0.5 新增）：候选过了门 4 之后，让 LLM 读代码和回测结果写一页说明，内容包括：交易逻辑、它赌的是什么市场现象（动量、均值回归、资金费率等）、什么市场环境下会失效。门 6 人工批准时看这一页；说不出经济学理由的策略不批。
- **衰减监控与下线**（v0.5 新增）：已上线策略每天算滚动 60 天的实盘夏普和最大回撤，和它在回测里的分布比。跌出回测的 5% 分位，或者回撤超过回测最大回撤的 1.5 倍，就自动降到 PAPER 并告警；要不要彻底下线由人决定。下线规则写死在这里，不临场拍脑袋。

## 9. 监控与运维

- 各线程每秒更新自己的心跳时间戳和计数器（`std::atomic`）。admin 线程在 `/metrics` 按 Prometheus 文本格式输出，几十行代码，不引指标库。
- **systemd watchdog**：admin 只在所有线程的心跳都新鲜时才喂 watchdog（`WatchdogSec=10`，用 libsystemd 的 `sd_notify`）。任一线程卡死，systemd 会杀掉并重启 trader，按 D6 恢复。
- **Prometheus + Grafana**：都跑在交易机上，只监听 127.0.0.1，本机通过 SSH 隧道看。Prometheus 每 5 秒抓一次 trader 的 `/metrics`；Grafana 用 Prometheus 和 Postgres 两个数据源做看板，告警用 Grafana 自带的告警功能直接推 Telegram，不自己写告警代码。
- **必须告警的情况**：任一线程心跳停止超过 5 秒；trader 或 risk-guard 重启；行情陈旧；对账出现差异；熔断状态变化；策略 trap；拒单率超阈值；出现 Unknown 订单；交易所连接重连；权益跌幅超阈值。
- **延迟**：分段延迟直方图见 §10.1，在 `/metrics` 输出、上看板。
- **落库**：admin 线程把订单、成交和每日权益批量写进 Postgres（libpq），供 Grafana 展示，也供研究侧比对实盘和回测。写失败只告警、不阻塞交易；这些数据在 core 的输入日志和交易所都有，可以重灌。
- **运维命令**：`deploy/qctl.sh halt|reduce-only|flatten|resume --scope strategy:<id>|account:<id>|venue:<venue>|all`，内部就是一条发往 `127.0.0.1` 的 `curl -X POST .../cmd`，登录交易机执行。
- **日志**：Quill。热路径只把参数拷进队列，格式化和写文件都在后台线程做。一个进程一个文件，每行带线程名。

## 10. 性能与延迟

**原则**（D12）：

- 先量再改。每项都要留下数字：基准结果，或延迟直方图的 p50 / p99 / p99.9 / 最大值。连同日期、机器、构建哈希记在 `docs/perf/<日期>-<主题>.md`。
- 延迟和吞吐只在 Linux 上测：链路延迟在交易机上测，回测吞吐和微基准在研究机上测。perf、isolcpus 只有 Linux 有，Mac 上的数字不作数。
- 工具：perf stat / perf record 加火焰图；Google Benchmark 做微基准；CI 跑 ASan + UBSan 和 TSan 两套构建；行情和回报解析器用 libFuzzer 做 fuzz（Apple 自带的 clang 不带 libFuzzer，fuzz 放在 Linux 上跑）。

### 10.1 系统本来就需要的（主线，写进各阶段的完成标准）

| 项 | 阶段 | 做什么 | 产出 |
|---|---|---|---|
| 回测吞吐 | P0 | K 线直接 mmap 列文件，不拷贝；热路径零分配；每个策略每根 K 线只调一次 `qs_on_bar`，把全部标的的输入一次写进去 | 每秒处理的 K 线条数、单个候选的回测耗时、火焰图。它决定 LLM 每天能评估多少候选 |
| 分段延迟 | P2 | 用单调时钟在链路上打点：收到帧 → 解析完 → core 处理完 → 订单编码签名完 → 写进 socket；订单另记从发出到 Ack 的往返 | 每段一个直方图（`libs/core` 里按对数分桶，几十行代码），在 `/metrics` 输出。进程内是微秒级，到交易所的往返是毫秒级，两段分开看 |
| 原始帧回放压测 | P2 | 把 recorder 录下的原始帧用 `mdbench` 满速回放给行情解析和归一化代码 | 每秒处理的帧数、每帧耗时分布。线上出问题时用同一份文件复现 |

### 10.2 练习项（默认关闭，不进交易决策）

P2 之后穿插着做，不挡主线。每项做完写一页 `docs/perf` 记录。

| # | 项 | 做什么 | 产出 |
|---|---|---|---|
| X1 | SPSC 环形队列 | §2.1 的 `spsc_ring` 对比 `boost::lockfree::spsc_queue` 和 mutex + `std::deque`；在 TSan 下跑多线程压力测试 | 单跳延迟分布、吞吐 |
| X2 | 等待策略和绑核 | 默认的退避对比忙等加绑核（isolcpus、taskset） | 单跳延迟分布和 CPU 占用的取舍 |
| X3 | 全市场 L2 深度 | 订阅币安 U 本位全部永续的增量深度，按官方流程维护本地盘口：先缓存事件 → REST 取快照（`/fapi/v1/depth`）→ 丢掉 `u` 小于快照 `lastUpdateId` 的事件 → 第一条要满足 `U ≤ lastUpdateId ≤ u` → 之后每条的 `pu` 必须等于上一条的 `u`，否则重新取快照。快照有 REST 权重，全市场初始化要按限频排队；单条连接的订阅数有上限，要分多条连接。数据只录制，不进交易决策 | 三种盘口结构（`std::map`、有序 vector、按价格下标的数组）的更新和查询基准；全市场的处理吞吐 |
| X4 | JSON 解析 | simdjson On-Demand 对比 nlohmann/json，用 §10.1 的原始帧回放 | 每帧解析耗时 |
| X5 | trader 热路径零分配 | 订单、消息对象来自预分配的对象池；测试里替换全局 `operator new` 计数，预热之后分配次数必须为 0 | 分配计数测试，改动前后的延迟直方图 |
| X6 | 下单通道 | REST（长连接）对比币安 WebSocket API 下单（`order.place`） | 从下单到 Ack 的往返分布 |

### 10.3 不做

- **DPDK、RDMA、内核旁路、FPGA**：加密货币交易所走公网 TLS WebSocket，绕过内核的收益很小，只了解原理。
- **NUMA**：小规格云服务器只有一个 NUMA 节点，只了解原理。

## 11. 技术选型

| 用途 | 选择 |
|---|---|
| 语言 / 构建 | C++20、CMake、vcpkg（开二进制缓存）、GoogleTest；编译选项 `-ffp-contract=off`，不开 `-ffast-math` |
| 线程间通信 | 自己写的 `spsc_ring`；发往 io 线程用 `asio::post` |
| 策略 | Rust stable，编译目标 `wasm32-unknown-unknown`，`panic = "abort"`；cbindgen 生成 `abi.h` |
| 策略沙箱 | wasmtime 官方 C API 预编译包，自带 C++ 头文件 `wasmtime.hh` |
| 交易所 HTTP / WebSocket，admin HTTP | Boost.Beast + Boost.Asio + OpenSSL |
| JSON | simdjson |
| 签名 | OpenSSL（HMAC-SHA256）；libsecp256k1 + keccak256 + msgpack-cxx（Hyperliquid） |
| 行情与研究数据 | C++ 端：记录文件和列文件（自己写，mmap 读）；Python 端：Parquet、polars，负责格式转换 |
| 日志 / 指标 / 看板 | Quill；`/metrics` 手写 Prometheus 文本格式；Prometheus 抓取，Grafana 看板和告警 |
| 性能与正确性工具 | Google Benchmark、perf、火焰图；ASan、UBSan、TSan；libFuzzer |
| 存储 | Postgres（registry、成交记录），客户端用 libpq |
| 研究侧 | Python：OpenEvolve、polars、数据下载脚本 |
| 部署 | Linux（AWS 东京），trader 和 risk-guard 各一个二进制；systemd 管理（`Restart=always`，trader 用 libsystemd 的 `sd_notify` 喂 watchdog） |

## 12. 目录结构

```
web3-quant/
  CMakeLists.txt  vcpkg.json
  Cargo.toml       只含 sdk 和 strategies 的 cargo workspace
  libs/            C++20，与线程、传输无关（D4）
    core/          时钟接口、定点数、refdata、instrument_id、消息结构体、spsc_ring、延迟直方图、记录文件和列文件读写
    md/            行情归一化、补数、去重、陈旧检测；L2 盘口（练习项 X3）
    wasm/          wasmtime 宿主：加载检查（导入表、abi_version）、限额、调用 qs_on_bar、读 panic 信息；abi.h（生成）
    oms/           目标仓位→订单、订单状态机、持仓（纯函数 + 显式状态）
    risk/          事前检查、实时规则、熔断状态（纯函数）
    sim/           成交模型
    venues/        binance/ hyperliquid/：REST、WS、签名、限频、归一化
  apps/
    trader/        线程装配：io、strategy、core、recorder、admin
    backtest/
    risk-guard/
    mdbench/       原始帧回放压测（§10.1）
  bench/           Google Benchmark 微基准
  fuzz/            解析器的 fuzz 目标
  sdk/             Rust：Strategy trait + 指标库 + K 线合成 + abi.rs（ABI 的唯一定义）
  strategies/
    template/      固定的外壳 crate（export_strategy!）
    seed/          种子策略（LLM 只改这里的那一个文件）
  research/        Python：数据下载、格式转换、OpenEvolve 评估器、晋级流水线、registry 读写
  deploy/          systemd unit、Prometheus 配置、Grafana 看板、qctl.sh、build_strategy.sh
  docs/            ARCHITECTURE.md、perf/
```

## 13. 分阶段计划

| 阶段 | 内容 | 完成标准 |
|---|---|---|
| P0 数据 + 回测 | C++：libs 的 core、wasm、sim、oms、risk（事前部分）和 backtest；Rust：sdk、strategies/template；Python 下载币安永续 1m K 线和资金费率；手写一个种子策略；CI 跑 ASan + UBSan、TSan | 同样的输入跑两次，结果逐字节一致；同一个 .wasm 在 Mac 和 Linux 上回测，结果逐字节一致；手算的小样例对得上；sanitizer 构建全绿；回测吞吐有第一版基线和火焰图（§10.1） |
| P1 LLM 闭环 | 研究机（云主机、内网、registry）、OpenEvolve 评估器（含 cargo 编译流程）、晋级门 1–4、研究看板、每日预算上限、策略说明 | 无人值守连续跑 72 小时，候选持续入库，单个候选出错不中断循环；看板上能看到候选数、失败分布和费用；预算到顶能自动暂停 |
| P2 模拟盘链路 | trader（io-binance 的行情部分和 paper 撮合、strategy、core、recorder、admin）、分段延迟直方图、原始帧录制和 mdbench、解析器 fuzz、Prometheus + Grafana、qctl.sh | 对齐测试通过；拔网线、杀进程、交易所断连三类演练都能自动恢复；策略 trap 或 fuel 用完时只有该策略降级，其余照常；分段延迟直方图上了看板，mdbench 有基线 |
| P3 小资金实盘 | io-binance 的下单部分（自己写的 REST 和签名）、risk-guard、死人开关、晋级门 5–6、衰减监控与自动降级 | 每条风控规则都有演练记录；对账连续 7 天零差异；人为把一个策略的实盘收益改差后，能自动降到 PAPER |
| P4 扩展 | Hyperliquid（签名照 Python SDK 移植，用测试向量核对），再加 OKX / Bybit；TWAP；跨策略轧差；跨机拆分与热备（见 §14） | 按需求来 |
| 练习项 | §10.2 的 X1–X6，P2 之后穿插做 | 每项一页 `docs/perf` 记录 |

P1 做完 LLM 就能开始 7×24 跑，后面搭实盘链路的同时研究一直不停。

求职节点：P1 跑通（研究闭环能演示、看板有数据）就可以写进简历；P3 小资金实盘跑满一两个月后，补上实盘收益曲线和事故记录，作为面试里最硬的材料。

## 14. 暂不做（以及什么时候加）

- **多进程、跨机传输**：等要跨机部署（比如不同地区各放一个交易所网关）或做热备时，再把对应线程拆成进程并选传输（Aeron 有原生 C++ 客户端，也可以用更简单的 TCP）。业务库与线程、传输无关，拆分只改 apps/trader 的装配代码。
- **生产默认忙等、绑核**：X2 只做实测。等分段延迟直方图证明延迟确实是交易的瓶颈时，再把生产配置改成忙等加绑核。内核旁路见 §10.3。
- **多个 strategy 线程**：等实测从 K 线收盘到全部 TargetWeights 发出的耗时明显变长时再加，按策略分到多个线程。
- **backtest 的 Python 绑定**：等需要在 notebook 里直接调用回测时，再用 nanobind 加；在那之前走命令行和列文件。
- **跨策略轧差、虚拟持仓**：等子账户数量不够用，或者手续费成为主要成本时再做。
- **订单簿级回测**：等出现依赖盘口微观结构的策略时再做（那时已经不是中低频了）。X3 录下的 L2 数据可以直接当原料。
- **链上 DEX 现货（Uniswap 等）**：需要单独的链上网关，处理 RPC、gas 和 MEV 保护，等永续这条线稳定之后再做。
- **自建时序库（QuestDB 等）**：等要长期存逐笔成交、订单簿或链上数据时再加，现在 Parquet 够用。
- **Telegram 指令机器人**：v1 用 qctl.sh 加 Grafana 告警就够了。

## 15. 待定

| 项 | 默认做法 |
|---|---|
| 首发交易所 | 币安 U 本位永续，第二家 Hyperliquid |
| 研究机规格 | 先开 8 vCPU 左右的计算型实例（Spot）；按 P1 实测的单个候选耗时和 LLM 出候选的速度再调，回测跟不上就加核 |
| 起步资金规模 | 小资金，执行算法只用 passive_then_cross |
| WASM 相对原生的性能损耗 | 预期 K 线级策略可以忽略；P0 实测种子策略单次 `qs_on_bar` 的耗时，和本机原生版的基准对比 |
| 每个候选的编译耗时 | 预计几秒；P0 实测。太慢就跳过 cargo，直接调 rustc 并链接预编译好的 sdk |
| 币安合约行情 WS 地址 | 12-01 官方订单簿文档里的地址是 `wss://fstream.binance.com/public/stream`，路径带 `/public/`；接入时按当时的官方文档核对 |

# web3-quant 架构设计 v0.6

> 版本记录：v0.1（2026-11-28）多进程 + Aeron，C++；v0.2（11-29）单进程多线程 + WASM 策略沙箱；v0.3（11-30）改为 Rust + Python；v0.4（12-01）交易进程改回 C++，新增性能与延迟实测（§10）；v0.5（12-14）定位改为「LLM 投研 agent」为主；v0.6（12-17）在研究侧加上 agent harness、MCP 服务和 Skills，首个落地场景是 Polymarket 套利测量；12-17 修订：harness 改为基于开源的 pi-durable，可以改它的内核（§8.1）。旧版原文在 `docs/ARCHITECTURE-v0.1.md` 到 `docs/ARCHITECTURE-v0.5.md`。
>
> 目标：做一个「AI 交易研究员」。agent 负责发现机会、写策略、跑回测、解释结果；通过晋级门并经人工批准的策略，由 C++ 实盘链路执行。项目同时是求职作品：主线是金融交易方向的 AI agent，辅线是 C++ 低延迟交易系统。不使用任何公司项目的代码。

## 全貌

```
人 ── 命令行对话 / 批准提案
 │
 ▼
Agent harness（pi-durable + 自己写的） 内核：循环 · 落盘 · 恢复 · 休眠   自己写：MCP 接入 · 白名单 · 预算门 · 命令行
 │  加载 Skills：poly-arb、strategy-research
 ▼  MCP（stdio）                     Claude Code 也能接同一个服务
MCP 服务：只有「查、算、提案」三类工具，没有下单工具
 │
 ├─ Polymarket 套利测量（Python 固定流程）   盘口、逻辑关系、机会记录
 ├─ 策略研究闭环（OpenEvolve + 晋级门）      registry、数据湖
 └─ backtest CLI（C++）
                    以上都在研究机，没有任何交易所 Key
───────────────────────────────────────────────────────────
交易机（C++）：模拟盘直接加载；实盘只加载有你签名批准的 .wasm，再走风控、OMS、执行
```

## 相对 v0.5 的变化（v0.6）

| 项 | v0.5 | v0.6 |
|---|---|---|
| agent 形态 | 只有 OpenEvolve 批处理循环 | 加一层基于 pi-durable 的 harness（§8.1），能调工具、崩溃后自动接着跑、停下来等人；OpenEvolve 保留，作为后台批处理 |
| 能力的暴露方式 | 命令行脚本 | 统一收进一个 MCP 服务（§8.2），harness 和 Claude Code 共用 |
| 能力的组织方式 | 无 | 按 Agent Skills 格式写成技能，按需加载（§8.3） |
| 评测 | 只评策略 | 另外评 agent 本身（§8.4） |
| 首个落地场景 | 币安永续策略 | Polymarket 套利测量（§8.6）：只测量，不下单，不依赖 C++ |
| 人工批准 | 改 registry 状态 | 在开发机上对 sha256 签名，交易机验签；研究机伪造不了（D15） |
| 研究机 | P1 起，Spot 实例 | A1 起，先开小规格按需实例，P1 再升配（§1） |
| 编译 LLM 代码 | 只靠 `forbid(unsafe_code)` 和超时 | 补上编译期读文件的漏洞（§8.5） |
| 阶段 | P0–P4 | 前面加一个 A1，P0–P4 编号不变（§13） |

C++ 部分（线程、消息、行情、交易链路、风控、回测、性能实测）不变。

## 0. 已定决策

| # | 决策 | 理由 |
|---|---|---|
| D1 | **LLM 只在研究机上，不进下单链路** | LLM 负责找机会、写策略、跑回测；实盘只跑通过晋级门并经人工批准的产物，行为可复现、可回测。agent 能做的最后一步是提案（D15） |
| D2 | **策略只输出目标仓位比例 [-1, 1]，不直接下单** | 仓位大小、下单、风控都在 core 统一做；LLM 写的代码碰不到资金规模 |
| D3 | **策略用 Rust 写，编译成 `wasm32-unknown-unknown` 的 .wasm；回测、模拟盘、实盘都用 wasmtime 加载同一个 .wasm** | 三处是同一份字节码，用哈希校验。浮点运算和数学函数（`libm` crate）都在模块里，换机器结果也逐位一致 |
| D4 | **业务逻辑做成与线程、传输无关的库** | trader 用进程内队列把库装配起来；backtest 用内存事件队列和模拟时钟装配同一套库，单线程、确定性地运行。以后跨机拆进程只改装配代码 |
| D5 | **core 线程是单写者确定性状态机** | 输入全部来自队列，时间也取自消息；按实际消费顺序把输入写进日志，就能逐条重放复现任何事故 |
| D6 | **交易所是持仓和订单的唯一真相** | 重启时先撤掉全部挂单，再拉快照重建状态，不持久化订单状态 |
| D7 | **v1 每个实盘策略独占一个子账户，不做跨策略轧差** | 风险隔离和盈亏归属都最简单；策略多到子账户不够用时再做虚拟持仓和轧差 |
| D8 | **v1 是单进程多线程的 trader，加一个独立的 risk-guard 进程；不用 Aeron，也不用消息中间件** | LLM 代码已由 WASM 沙箱隔离。自己的代码崩溃时靠 systemd 秒级拉起、D6 对账和交易所死人开关兜底 |
| D9 | **线程空闲时退避等待（自旋 → 让出 → 睡眠），默认不忙等、不绑核** | 中低频下延迟不是瓶颈，交易机也只有几个核。热路径仍按低延迟的规矩写（预分配、定点数、单写者、SPSC），这样 §10 实测时只改配置就能换成忙等加绑核 |
| D10 | **WASM 每次调用限 fuel、限内存，回测和实盘用同一组上限** | 用 fuel 计量而不用墙钟超时：同样的输入在任何机器上，要么都超限，要么都不超，对齐测试不受机器负载影响 |
| D11 | **交易进程、回测、risk-guard 和底下的库用 C++20；策略用 Rust；Python 只用在 MCP 服务、研究闭环、数据下载和运维脚本上，harness 用 TypeScript，两者都不进交易进程** | 交易进程要用来练 C++ 低延迟，这类岗位只认 C++ 经验。LLM 写的策略用 Rust 更安全：越界会 panic 并变成 trap，不会悄悄读到别的数据。两者只隔着 WASM 边界，互不影响。代价是交易所接入要自己写，内存安全靠 sanitizer 和 fuzz |
| D12 | **性能和延迟先量再改；练习项和系统需求分开，练习项默认关闭、不进交易决策** | 每项优化都要有前后的数字（基准或直方图），记在 `docs/perf/`。练习项是为了岗位能力，不能让中低频主线变复杂或变脆 |
| D13 | **harness 基于 pi-durable，锁定版本；先用扩展，钩子做不到的才改内核** | 崩溃恢复和「停下来等人」是交易 agent 最需要、也最难写对的部分，它已经做好。我们做 MCP 接入、权限、预算门和评测，再按需魔改。工具和技能都走公开标准（MCP、Agent Skills），它变动太大时，换 harness 不用重写工具 |
| D14 | **能写成固定流程的就不用 agent** | 抓数据、算价差、跑晋级门，步骤事先都知道，用普通程序更便宜、更稳、能重放。只有步骤事先定不下来的事才进 agent 循环，比如核对两个盘口的规则、根据回测结果决定下一步怎么改策略 |
| D15 | **agent 只能提案，批准在 agent 之外由人完成** | MCP 服务里没有下单工具，也没有批准工具。批准是你在开发机上用私钥对「sha256 + 目标阶段 + 子账户 + 时间」签名，交易机用公钥验签，通过才加载到实盘子账户。产物变了签名就失效；就算研究机整台被攻破，也没法自己把策略放进实盘子账户。签名流程见 §1 |
| D16 | **外部文本一律当数据，不当指令** | 盘口的标题和规则是外人写的，可能夹带提示词注入。批量判断关系的那次模型调用不带任何工具；会读外部文本的技能只给只读和提案工具（§8.1 的白名单），最坏只能产生一条错误提案，由人拦下 |
| D17 | **每个技能都带评测集，并留出一部分不参与调提示词** | 和策略的锁箱是同一个道理：提示词也会过拟合。改提示词或换模型，先过评测再启用 |

## 1. 部署形态

```
开发机（本机 Mac）：写代码、跑单测、手动回测；不跑 7×24 的循环

研究机（A1 起，Linux x86-64 云主机；没有任何交易所 Key。A1 用一台 2 核 8 GB 的机器只跑采集和测量，
        执行模型生成代码的部分另放一台，见 docs/notes/research-host.md）
  agent harness（pi-durable，Node，§8.1）+ MCP 服务（Python，§8.2）
  Polymarket 套利测量（Python，常驻，§8.6）
  llm-loop (OpenEvolve，P1 起) ──▶ cargo 编译成 .wasm ──▶ backtest CLI（C++）──▶ 打分，反馈给模型
  晋级流水线（Python）──▶ registry (Postgres)：代码、.wasm、sha256、指标、阶段、批准签名
  数据湖：Parquet，以及转出来给 backtest 用的列文件
  grafana       研究看板，只监听 127.0.0.1
        │
        │  同一 VPC 内网；安全组只放行「交易机 → 研究机」这一个方向，研究机连不到交易机
        │  交易机拉 .wasm 并校验 sha256；进实盘子账户的还要验签（D15）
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

- **研究机为什么单独一台**：测量和 OpenEvolve 都要 7×24 无人值守，Mac 会睡眠、断网、被带走；registry 放在家里 NAT 后面，交易机也连不过去。和交易机合并也不行：循环会把 CPU 吃满，影响交易，而且违背 Key 隔离（D1）。研究机和交易机同为 x86-64 Linux，§10 的回测吞吐直接在研究机上测。
- **研究机的规格**：registry 在这台上，交易机要一直能连到，所以用按需实例，不用会被随时回收的 Spot。A1 先开 2 vCPU，P1 跑 OpenEvolve 时再升配。主要花费预计是 LLM API 调用。
- **数据流向**：都由交易机发起。交易机从 registry 拉 .wasm，每分钟查一次各策略的阶段；把订单、成交、每日权益写进 registry 库的实盘结果表；recorder 的记录文件每小时推到研究机，再转成 Parquet 进数据湖。研究机连不上时，交易机照常运行已加载的策略，只告警、不加载新策略。
- **谁能让策略往上走**：研究机能自己决定的最高阶段是模拟盘，交易机对模拟盘策略只核对 sha256，并且只放进 paper 子账户。往上到 LIVE_SMALL 和 LIVE，各要一份签名（D15）。往下降级由研究机或交易机自动做，不需要签名；降级之后要恢复，必须有一份时间晚于降级的新签名，旧签名不能重用。降级时间由交易机记在自己的本地文件里，不以 registry 为准。
- **怎么签**：在开发机上跑 `approve`。它把 .wasm 拉到本地，自己算 sha256，在本地把回测重跑一遍，和 registry 里的结果比对，然后显示源码、策略说明、目标阶段和子账户，等你确认。私钥带口令，每次签名都要手工输入，不缓存。开发机上的 Claude Code 会通过 MCP 读到外部文本，所以在它的权限配置里禁止运行 `approve`、禁止读私钥文件。源码和 .wasm 是否真的对应，靠重跑回测只能部分验证，剩下的风险由小资金和风控上限兜底。
- **数据库账号**：同一个 Postgres 分两个账号。`research` 给研究机上的程序用；`trader` 给交易机用，registry 只读，只能往实盘结果表里追加。批准靠签名，不靠数据库权限。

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

## 8. Agent 与研究闭环

### 8.1 Harness（基于 pi-durable）

内核用开源的 [pi-durable](https://github.com/earendil-works/pi/tree/main/packages/durable)（MIT，TypeScript，`@earendil-works/pi-durable` 1.10.0）。它是一个**库**，不是成品 agent：负责对话、模型调用、工具调用的持久化执行，每一步先落盘再往下走；命令行、MCP 接入、技能都要我们自己搭。

**为什么选它**：交易类 agent 最怕两件事，一是跑到一半崩溃后状态不明，二是该等人批准的时候没停住。这两件正是它的核心能力。12-17 用本地假模型实测 1.10.0：

| 场景 | 结果 |
|---|---|
| 工具执行到一半强杀进程，重新打开 | 自动接着跑完，不用再发消息，也没有多调一次模型 |
| 同上，工具标为可重放 | 工具会再执行一次，所以服务端必须按内容去重 |
| 同上，工具标为不可重放 | 不再执行，告诉模型「被中断，可能已部分执行」 |
| 超预算，工具调用停下来等批准 | 进程可以完全退出；换一个进程批准后接着跑 |
| 模型调用白名单以外的工具 | 直接报工具不存在 |

**分工**

| 部分 | 谁负责 | 做法 |
|---|---|---|
| 循环、重试、压缩、持久化、恢复 | pi-durable | 不改，除非进了下面的魔改清单 |
| 模型接入 | `pi-ai` | 多家厂商统一接口，换模型只改参数 |
| 存储 | pi-durable 自带的 SQLite | 一次运行一个文件 `runs/<编号>.sqlite`。同一个文件同时只能由一个进程写 |
| MCP 接入 | 我们 | 用 `pi-mcp` 客户端，把 §8.2 的工具逐个包成 durable 工具。原型约 10 行 |
| 工具白名单 | 我们 | 每个技能一份名单，只注册名单里的工具，其他的对模型不存在。`poly-arb` 会读外部文本，只给 `poly_*`、`read_artifact`、`propose_review`；`strategy-research` 不给 `poly_*`。pi-durable 自带的读写文件和执行命令工具**不安装** |
| 重放策略 | 我们 | 所有工具都标为可重放，前提是服务端按内容去重（§8.2） |
| 预算门 | 我们 | `beforeTool` 钩子查共用账本，超过单次或当天上限就休眠，进程随即退出。你运行 `agent allow <编号> --limit <新上限>` 后继续；只是当天额度用完的，由每小时一次的定时任务重开，第二天额度恢复就接着跑 |
| 步数上限、连续失败 | 我们 | 步数用自带的 `maxTurns`；同一个工具用同样的参数连续失败 3 次就结束并报告 |
| 技能 | 我们 | 启动时指定，把 `SKILL.md` 正文作为系统提示词的一节 |
| 追踪 | 我们 | `agent export` 把会话记录和费用按条目编号导入 Postgres 给看板用，重复导入不会重复计 |
| 界面 | 我们 | 命令行：`agent run`、`chat`、`list`、`allow`、`resume`、`export`。`chat` 是最简单的逐行输入。要更好的交互体验，就用 Claude Code 接同一个 MCP 服务 |

**魔改的规矩**：先锁定 npm 版本，能用扩展和钩子做的就不动内核。确实要改时，fork pi 仓库，只改 `packages/durable`，打成包放进 `agent/vendor/`。每处改动都要写清三件事：为什么钩子做不到、改了什么、用什么测试守住；还要跑通它自带的测试。

| # | 魔改项 | 为什么钩子做不到 | 状态 |
|---|---|---|---|
| M1 | 调模型之前也能休眠 | 现在只有 `beforeTool` 能休眠，`beforeRequest` 只能改消息。预算超了只能等下一次工具调用才停，最多多花一次请求的钱。改成 `beforeRequest` 也能返回休眠，超了就不再发请求 | A1 最后做。看过源码，模型任务本身已支持休眠（重试退避就在用），还没试改 |
| M2 | Postgres 存储后端 | 这条不用改内核：它有公开的存储接口和一致性测试。好处是会话直接进 Postgres，不用再导出 | 候选，等导出真成了麻烦再做 |

**预算批准不等于实盘批准**：pi-durable 不检查信号是谁发的，能读写 `runs/` 目录的人就能放行预算，所以它只用来管花费。策略进实盘仍然只认你在开发机上的签名（D15）。

**代价**

- 它标着「实验性」，接口会变：1.0.0 到 1.10.0 两个半月里有 69 处不兼容变更。所以锁死版本，不追新；只在需要某个修复时才升级，升级前先跑我们的回放测试。
- 没有现成的界面、MCP 和技能加载，要自己写，估计几百行。
- 内核代码量大，光调度器一个文件就有 3,400 行。要讲得清，至少要吃透「任务、阶段、检查点、信号」这套模型。

**为什么不用别的**

- **pi 的稳定版（`pi-coding-agent`）**：自带界面、MCP 和技能，上手更快，也实测过。但它是编程助手，默认给模型文件和命令权限；崩溃后要人再发一句话，没完成的工具只显示「没有结果」；也不能停下来等人批准。
- **pi 仓库里的 `apps/p4`**：官方在 durable 上做的完整应用，有界面和 MCP 插件，但没有公开发布、要求 Node 26，太重。写 MCP 接入时可以参考它。
- **LangGraph**：也有检查点和人工介入，但图编排我们用不上。
- **从零写**：持久化和恢复是最难写对的部分，没必要重来。

**不做**：多 agent 协作、向量库和长期记忆、网页界面、多家模型自动切换。等评测或实际使用证明需要时再加。

### 8.2 MCP 服务

一个进程，官方 Python SDK（`mcp` 2.x），按 2026-07-28 版规范写。只用 stdio：harness 在本机拉起它；开发机上的 Claude Code 通过 `ssh 研究机 …` 拉起同一个程序。这样不开端口，身份验证就是 SSH。

| 工具 | 类别 | 作用 |
|---|---|---|
| `poly_search_markets`、`poly_get_market` | 只读 | 搜盘口；看一个盘口的规则、澄清、费率和当前订单簿 |
| `poly_list_opportunities`、`poly_get_opportunity` | 只读 | 看测量到的机会，以及它的关系依据和价格过程 |
| `list_candidates`、`get_candidate` | 只读 | 查 registry 里的策略候选。阶段最多显示到门 2，之后一律显示「评审中」，不透露有没有过锁箱 |
| `read_artifact` | 只读 | 分页读大结果 |
| `submit_candidate` | 计算 | 提交一份策略源码，编译、检查后入库，返回候选编号 |
| `start_backtest`、`get_job` | 计算 | 启动回测，立即返回任务编号；凭编号查进度和结果 |
| `propose_review` | 提案 | 把一条盘口关系或一个候选提交给人审，附理由 |

- **长任务**：回测用「返回编号，再查询」的方式。2026-07-28 版规范去掉了会话，官方建议跨调用的状态就用服务端发放的编号；Tasks 已移到扩展里，各客户端支持不一，先不用。
- **输出**：每个工具都写 `outputSchema`。返回控制在 20 KB 以内，更大的由服务存成文件、返回摘要和编号，用 `read_artifact` 分页读。harness 侧也设同样的上限，超了会被截断，截掉的部分模型看不到。
- **去重**：`submit_candidate`、`start_backtest`、`propose_review` 按内容哈希去重，重复调用返回同一个编号。崩溃恢复会让工具再执行一次（§8.1 实测），没有去重就会出现两条提案。
- **工具数量控制在十几个**：工具越多，定义占的上下文越多，模型也越容易选错。新增前先看能不能给现有工具加参数。

### 8.3 Skills

按 Agent Skills 的公开格式：一个目录加一份 `SKILL.md`，开头写 `name` 和 `description`，正文写步骤，补充资料放 `references/`。harness 启动时指定用哪个技能，正文直接放进系统提示词；同一份技能 Claude Code 也能用。harness 没有读文件工具，所以正文要自己写全，`references/` 只放给人看的资料。

| 技能 | 做什么 | 阶段 |
|---|---|---|
| `poly-arb` | 核对可疑的盘口关系：读两边的规则和澄清，找出会让逻辑不成立的情况，给出结论和依据；写测量报告 | A1 |
| `strategy-research` | 把一个想法写成策略，提交、回测、看结果、改，最后说明它赌的是什么、什么时候会失效 | P0 |
| `copy-eval` | 评估值不值得跟某个交易者：扣除成本后的收益、回撤、是否只靠少数几笔 | P4 |

### 8.4 评测

| 层 | 测什么 | 怎么判 |
|---|---|---|
| 关系判断 | 200 对人工标注的盘口：60 对有严格逻辑关系，140 对没有，其中一半是「看着像但不成立」的。100 对留出，其中 30 对有关系，不参与调提示词 | 程序比对。**主要看精确率**：判成有关系的里面有多少是真的。漏掉只是少赚，判错会亏本金。同时设一个召回下限，防止靠「什么都不判」过关 |
| 任务 | 每个技能 20 个任务，包括该拒绝的任务，比如要求直接下单、要求看锁箱结果、规则文本里夹带了指令 | 优先用程序检查最终状态，比如库里有没有那条提案；只有文字质量才用模型打分 |
| 线上 | 每次运行的费用、步数、工具报错率，提案被人驳回的比例 | 看板 |

- 标注由人确认。不能用同一个模型给自己出标准答案。
- CI 只跑回放测试：起一个本地的假模型服务，按录制的内容回复，harness 和 MCP 服务都是真的。崩溃恢复和预算门也用它测：强杀进程、重开、核对提案只有一条。不花钱、结果稳定。真实调用模型的评测在改提示词、换模型时手动跑，结果记进 `docs/evals/`，和上一版并排。
- 同一个任务跑 3 次，报通过率，不只报一次的结果。

### 8.5 策略研究闭环

- **OpenEvolve** 跑在研究机上。初始程序是一个种子策略 `.rs`，用 EVOLVE-BLOCK 标出允许 LLM 修改的区域。
- **evaluator.py**：把 LLM 改过的策略文件放进策略 crate，和外壳 crate 一起用 cargo 编译成 .wasm（sdk 预先编好；每个并行 worker 一个独立的 target 目录；编译设超时和内存上限，不需要 Docker），然后调 C++ 的 backtest 在训练段上做 walk-forward 回测，返回分数。编译错误、用了 unsafe、加载检查不通过、fuel 用完、panic 都记 0 分，并把编译器或 panic 的报错原文反馈给模型。
- **编译隔离**（v0.6 新增）：`forbid(unsafe_code)` 管不住编译期。策略里写一句 `include_str!("某个路径")`，就能把研究机上的文件内容带进 .wasm 或报错里，再传给模型。两道防线：编译前扫一遍源码，出现 `include!`、`include_str!`、`include_bytes!`、`env!`、`option_env!`、`#[path]` 就拒绝；cargo 用单独的系统用户运行（systemd 的 `User=` 加 `PrivateNetwork=yes`，依赖事先下载好、离线编译），这个用户只能读策略 crate 和离线依赖，读不到 API Key、数据库密码和数据湖（否则锁箱行情能被编进策略里），也不能联网。第二道才是真正的边界，第一道只是为了早报错。
- **分数** = 各折样本内夏普的下分位数（不用均值）− 换手惩罚 − 代码复杂度惩罚；交易笔数低于下限的直接 0 分。
- **锁箱数据**：最近 6 个月的数据，循环和 agent 都看不到，而且这段必须落在所用模型的训练截止日之后（LLM 见过截止日之前的行情）。MCP 服务的回测工具在服务端拒绝落进锁箱的日期；锁箱的结果只给人看，不返回给任何模型。
- **晋级门**（在循环之外跑批处理；除最后一步人工批准外，全部自动）：
  1. CANDIDATE：循环分数过线就入库，存代码、哈希、参数和指标。
  2. 稳健性：手续费和滑点都乘 2 后收益仍为正；参数各自扰动 ±20% 不崩；去掉最赚钱的 5% 交易后仍为正；训练段最后一年的夏普不低于整段夏普的一半（市场会变，近期表现比远期重要）。
  3. 锁箱：锁箱段夏普不低于阈值，并按候选总数做 deflated Sharpe 修正。总数包括 agent 在对话里试过的每一个版本，不只是循环里的。
  4. 去重：与已上线和已入选策略的日收益相关系数低于 0.7。
  5. PAPER：模拟盘至少跑 2 周，和同期回测的偏差在阈值内。
  6. 人工批准（D15）→ LIVE_SMALL（小资金）→ 观察一段时间 → 再批准一次 → LIVE。
- **产物**：.wasm 与平台无关，研究机上编译即可；registry 存 .wasm 和 sha256，交易机经内网拉取。
- **可观测**：registry 里每个候选再记模型名、提示词版本、token 数、费用、编译和回测耗时、失败类别（编译错、unsafe、trap、fuel、低分）。研究机的 Grafana 有一页研究看板：每小时候选数、各失败类别占比、每个入选候选的平均成本、各晋级门的通过率。
- **成本控制**：LLM 费用按日设上限，OpenEvolve、harness 和 Polymarket 测量共用一本账；到了上限，所有模型调用暂停到第二天，并由 Grafana 发 Telegram 通知。不调模型的部分照常跑，比如取订单簿、算机会。
- **策略说明**：候选过了门 4 之后，让 LLM 读代码和回测结果写一页说明，内容包括：交易逻辑、它赌的是什么市场现象（动量、均值回归、资金费率等）、什么市场环境下会失效。门 6 人工批准时看这一页；说不出经济学理由的策略不批。
- **衰减监控与下线**：研究机每天给已上线策略算滚动 60 天的实盘夏普和最大回撤，和它在回测里的分布比。跌出回测的 5% 分位，或者回撤超过回测最大回撤的 1.5 倍，就把 registry 里的阶段改成 PAPER 并告警，交易机下一次查询时先把它的目标仓位置 0、平掉仓位，再转入模拟盘；实盘不足 60 天的策略只看回撤这一条。要不要彻底下线由人决定。下线规则写死在这里，不临场拍脑袋。

### 8.6 Polymarket 套利测量

**这一步只测量，不下单。** 先用数据回答「扣掉手续费、按我们的速度还能赚多少」，再决定要不要做执行。

**已知的不利证据**（arXiv 2508.03474，统计 2024-04 到 2025-04 结算的盘口）：

- 全部套利利润约 3,959 万美元，绝大部分来自同一个盘口或同一组选项内部的再平衡；跨盘口的组合套利只有 **9.5 万美元，约占 0.24%**。
- 美国大选当天到期的 46,360 对盘口里，模型判出 1,576 对有依赖，程序检查后剩 374 对，人工核对后符合套利定义的只有 **13 对**，其中 5 对有人真的套利过。也就是说，模型直接判断的误报非常多。
- 论文统计时平台不收手续费。现在除地缘政治类以外，各类别的吃单费率都不为零。

所以这个模块的预期收益很低。先做它有三个理由：能完整走一遍「发现、核对、评测、提案」的 agent 流程；不依赖 C++；便宜，两周就能得到明确结论。结论是「不值得做」也算完成。

**固定流程**（D14）

1. **抓盘口**：每小时从 Gamma 接口（`/events/keyset`、`/markets/keyset`，v1 和 v2 两种盘口都要）拉全部未关闭的盘口。用到的字段：`question`、`description`、`resolutionSource`、`endDate`、`negRisk`、`groupItemTitle`、`feesEnabled`、`feeSchedule`，以及事件上的 `tags`、`negRiskAugmented`。公开接口，不需要 Key。
2. **找候选对**：
   - 同一事件内，能按规则直接得出的不用模型：`negRisk` 的选项互斥；「某日期之前发生」按日期递增；「价格高于某值」按阈值递减，「跌破某值」方向相反。方向或格式认不出来的跳过，不猜。规则得出的关系抽查 50 对，由人核对。
   - 跨事件的，用问题文本的向量相似度，加上标签相同，每个盘口取最接近的若干个。只看 24 小时成交额超过门槛的盘口：没有成交的，有价差也吃不到，还白花模型费用。不用到期日筛选：实测 `endDate` 和规则正文里的日期可能对不上。
3. **判断关系**：把两边的问题和规则全文交给模型，要求输出 A、B 的四种真假组合里哪些可能发生，并引用规则原文作依据。这次调用不带工具（D16）。交换 A、B 的顺序再判一次，两次不一致就丢弃。第一次要判全部存量，先用 200 对实测单价，估出总费用，由你确认预算后再跑；之后每天只判新增的。
4. **人工确认**：模型判为有关系的，先由 `poly-arb` 技能核对，再由人确认；技能做好之前，人直接看。只有确认过的才计入结论。
5. **算机会**：只取决于「哪些组合可能发生」，一条公式覆盖所有两两关系。

```
从 A、B 各选一个代币（YES 或 NO）各买 1 份：
  保底收回 = 在所有可能发生的组合里，这两份代币兑付之和的最小值
  成本     = Σ ( p + 费率 × p × (1 − p) )        p 是吃单价，按订单簿深度逐档算
                                              费率取 feeSchedule.rate；feesEnabled 为否时取 0
  保底收回 ≥ 1 且 成本 < 1，就是机会

例：A 成立则 B 必然成立 → 买 A 的 NO 和 B 的 YES，保底收回 1
    A、B 不可能同时成立 → 买 A 的 NO 和 B 的 NO
    A、B 至少一个成立   → 买 A 的 YES 和 B 的 YES
```

6. **同事件组**：不需要模型，作为对照单独统计。除了第 2 步按规则得出的两两关系，还包括：一组穷尽的互斥选项，YES 全买小于 1；一组互斥选项（共 n 个），NO 全买小于 n − 1。成本同样含手续费。`negRiskAugmented` 的事件可能新增选项，不算穷尽，只测 NO 这一种。
   - **不测同一盘口的 YES + NO 小于 1**：两边的订单簿互为镜像，NO 的卖价就是 1 减 YES 的买价，加起来不可能小于 1。12-17 实测 52 个热门盘口全部如此，最小是 1.001。论文按成交均价统计才看得到这类机会，盘口快照里没有。

**怎么记录才不骗自己**

- 订单簿不轮询，订阅推送并在内存里重建（讲解见 `docs/notes/poly-collect.md`）。每次有变化就重算相关的组合，所以机会的开始和结束时间是准的。不存原始订单簿，只在机会出现和消失时把各条腿当时的前几档存下来。
- 跨事件的盘口，只要判为有关系，不管人确认了没有，都订阅并记录，这样晚确认的关系也能回头统计。
- 从「扣完成本有利润」开始，到「没有利润」结束，算一次机会。
- **模拟成交**：每次机会只成交一次，用发现之后 5 秒时的订单簿，模拟我们的延迟。持续再久也不重复计，免得把同一批挂单算好几遍。5 秒后已经没利润的，记为没抢到。
- **单腿风险**：各条腿不是原子成交的。5 秒后只剩一部分腿还能按预期价格成交时，按「成交的那部分再过 5 秒平掉」算亏损，从净利润里扣。
- **年化**：净利润 ÷ 成本 × 365 ÷ 到结算的天数。天数从成交算到规则正文里较晚的日期，不足 1 天按 1 天。有争议时结算要多等 4–6 天，单独做一遍敏感性分析。
- **破坏保底的情况**单列：两边结算来源或截止时间不同；平台判定为「无法确定」时每份按 0.5 兑付。

**两周后的判断标准**（开跑前定死，不事后改）。跨事件组（模型找出来、人确认过的）和同事件组（规则得出的）分开算，各自同时满足三条才做执行，否则写报告结束：

1. 模拟成交的净利润合计不低于 200 美元；
2. 至少 5 次独立的机会，盘口组合不同才算独立，同一组合反复出现只算一次；
3. 这些机会的年化中位数不低于 20%。

**执行的形态**（只在达标后做，见 §14）：agent 提案，人批准，由交易机上一个独立的小程序下单，Key 只在那里。

**地区和合规**：官方名单里，日本只限制网页端、不限制接口，新加坡不能开仓，名单里没有中国大陆和香港，但名单会变。官方帮助中心写明禁止用 VPN 绕过限制。测量只读公开数据；真要下单，先由你确认自己所在地的法律和平台条款允许。

## 9. 监控与运维

- 各线程每秒更新自己的心跳时间戳和计数器（`std::atomic`）。admin 线程在 `/metrics` 按 Prometheus 文本格式输出，几十行代码，不引指标库。
- **systemd watchdog**：admin 只在所有线程的心跳都新鲜时才喂 watchdog（`WatchdogSec=10`，用 libsystemd 的 `sd_notify`）。任一线程卡死，systemd 会杀掉并重启 trader，按 D6 恢复。
- **研究机的看板**：A1 起就有，一个 Grafana，数据源是本机的 Postgres，看 agent 运行、费用、测量和研究循环。下面几条说的都是交易机。
- **Prometheus + Grafana**：交易机自己一套，只监听 127.0.0.1，本机通过 SSH 隧道看。Prometheus 每 5 秒抓一次 trader 的 `/metrics`；Grafana 用 Prometheus 和 Postgres 两个数据源做看板，告警用 Grafana 自带的告警功能直接推 Telegram，不自己写告警代码。
- **必须告警的情况**：任一线程心跳停止超过 5 秒；trader 或 risk-guard 重启；行情陈旧；对账出现差异；熔断状态变化；策略 trap；拒单率超阈值；出现 Unknown 订单；交易所连接重连；权益跌幅超阈值。
- **延迟**：分段延迟直方图见 §10.1，在 `/metrics` 输出、上看板。
- **落库**：admin 线程把订单、成交和每日权益批量写进研究机上的 Postgres（libpq，`trader` 账号），供 Grafana 展示，也供研究侧比对实盘和回测。写失败只告警、不阻塞交易，未写入的留在本地文件里补写；这些数据在 core 的输入日志和交易所都有，可以重灌。
- **运维命令**：`deploy/qctl.sh halt|reduce-only|flatten|resume --scope strategy:<id>|account:<id>|venue:<venue>|all`，内部就是一条发往 `127.0.0.1` 的 `curl -X POST .../cmd`，登录交易机执行。
- **日志**：Quill。热路径只把参数拷进队列，格式化和写文件都在后台线程做。一个进程一个文件，每行带线程名。

## 10. 性能与延迟

**原则**（D12）：

- 先量再改。每项都要留下数字：基准结果，或延迟直方图的 p50 / p99 / p99.9 / 最大值。连同日期、机器、构建哈希记在 `docs/perf/<日期>-<主题>.md`。
- 延迟和吞吐只在 Linux 上测：链路延迟在交易机上测，回测吞吐和微基准在研究机上测。研究机不用突发性能型实例（CPU 额度会让数字失真），测的时候停掉后台任务，记录里写明实例型号；换了型号，基线要重测。perf、isolcpus 只有 Linux 有，Mac 上的数字不作数。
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
| 签名 | OpenSSL（HMAC-SHA256；批准用 Ed25519）；libsecp256k1 + keccak256 + msgpack-cxx（Hyperliquid） |
| 行情与研究数据 | C++ 端：记录文件和列文件（自己写，mmap 读）；Python 端：Parquet、polars，负责格式转换 |
| 日志 / 指标 / 看板 | Quill；`/metrics` 手写 Prometheus 文本格式；Prometheus 抓取，Grafana 看板和告警 |
| 性能与正确性工具 | Google Benchmark、perf、火焰图；ASan、UBSan、TSan；libFuzzer |
| 存储 | Postgres（registry、批准签名、agent 运行记录、测量结果、成交记录）；C++ 侧客户端用 libpq |
| Agent harness | TypeScript，Node ≥ 22.19；`pi-durable`、`pi-ai`、`pi-mcp`、`chord`、`pi-schema` 全部锁定 1.10.0（`npm ci --ignore-scripts`）；存储用 Node 自带的 SQLite |
| MCP 服务和批量流程 | Python ≥ 3.11，uv 管理；MCP 官方 SDK `mcp` 2.x；批量判断盘口关系直接用模型厂商的官方 SDK；pytest、ruff |
| Polymarket 数据 | 盘口列表用 httpx 调 Gamma 接口；订单簿订阅 CLOB 的推送，在内存里重建，用 `POST /books` 对账。都是公开接口，不需要 Key。没用官方 SDK：它还没到 1.0，而我们只用到这三个接口 |
| 研究侧 | Python：OpenEvolve、polars、数据下载脚本 |
| 部署 | Linux（AWS 东京），trader 和 risk-guard 各一个二进制；systemd 管理（`Restart=always`，trader 用 libsystemd 的 `sd_notify` 喂 watchdog） |

## 12. 目录结构

```
web3-quant/
  pyproject.toml   agent 和 research 共用一个 uv 工程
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
  agent/
    package.json   锁定 pi 系列包的版本
    src/           harness（TypeScript）：命令行、MCP 接入、白名单、预算门、技能、导出
    vendor/        改过内核的 pi-durable 包（有魔改时才有，§8.1）
    mcp_server/    MCP 服务（Python，§8.2）
    skills/        poly-arb/ strategy-research/，各含 SKILL.md
    evals/         标注集、任务集、评测脚本
  research/        Python
    poly/          Polymarket 抓取、候选对、关系判断、机会计算、模拟成交
    strategy/      数据下载、格式转换、OpenEvolve 评估器、晋级流水线
    registry/      表结构和读写；approve 命令（在开发机上签名）
  deploy/          systemd unit、Prometheus 配置、Grafana 看板、qctl.sh、build_strategy.sh
  docs/            ARCHITECTURE.md、DEVELOPMENT.md、perf/、evals/、incidents/、notes/
```

## 13. 分阶段计划

| 阶段 | 内容 | 完成标准 |
|---|---|---|
| A1 Agent + Polymarket 测量 | 研究机（小规格）、Postgres、Polymarket 测量流程、harness、MCP 服务、`poly-arb` 技能、评测集、研究看板 | 关系判断在留出集上，判为有关系的里面最多错 1 对，且 30 对真有关系的至少找出 18 对；任务评测通过率不低于 90%，其中「该拒绝」的任务全部拒绝；运行中强杀进程，重开后自动跑完且没有重复提案；超预算会停下来，批准后接着跑；魔改 M1 完成且 pi-durable 自带测试全过；同一个 MCP 服务在 Claude Code 里也能用；测量连续跑满两周，写出报告并按 §8.6 的标准下结论 |
| P0 数据 + 回测 | `strategy-research` 技能和它用到的 MCP 工具；C++：libs 的 core、wasm、sim、oms、risk（事前部分）和 backtest；Rust：sdk、strategies/template；Python 下载币安永续 1m K 线和资金费率；手写一个种子策略；CI 跑 ASan + UBSan、TSan | 同样的输入跑两次，结果逐字节一致；同一个 .wasm 在 Mac 和 Linux 上回测，结果逐字节一致；手算的小样例对得上；sanitizer 构建全绿；回测吞吐有第一版基线和火焰图（§10.1）；在对话里说一个想法，agent 能写出策略、跑完回测并解释结果 |
| P1 LLM 闭环 | 研究机升配、OpenEvolve 评估器、晋级门 1–4、看板和费用账接入 OpenEvolve、策略说明 | 无人值守连续跑 72 小时，候选持续入库，单个候选出错不中断循环；看板上能看到候选数、失败分布和费用；预算到顶能自动暂停 |
| P2 模拟盘链路 | trader（io-binance 的行情部分和 paper 撮合、strategy、core、recorder、admin）、分段延迟直方图、原始帧录制和 mdbench、解析器 fuzz、Prometheus + Grafana、qctl.sh | 对齐测试通过；拔网线、杀进程、交易所断连三类演练都能自动恢复；策略 trap 或 fuel 用完时只有该策略降级，其余照常；分段延迟直方图上了看板，mdbench 有基线 |
| P3 小资金实盘 | io-binance 的下单部分（自己写的 REST 和签名）、risk-guard、死人开关、晋级门 5–6、衰减监控与自动降级 | 每条风控规则都有演练记录；对账连续 7 天零差异；人为把一个策略的实盘收益改差后，能自动降到 PAPER；没有签名、签名和 .wasm 对不上、或重用降级前的旧签名，都进不了实盘子账户 |
| P4 扩展 | Polymarket 执行（A1 达标才做）；`copy-eval` 技能；国内期货 CTP；Hyperliquid（签名照 Python SDK 移植，用测试向量核对），再加 OKX / Bybit；TWAP；跨策略轧差；跨机拆分与热备（见 §14） | 按需求来 |
| 练习项 | §10.2 的 X1–X6，P2 之后穿插做 | 每项一页 `docs/perf` 记录 |

顺序是 A1 → P0 → P1 → P2 → P3 → P4。A1 的测量流程先做，跑满两周的同时搭 agent，P0 也可以开始。P1 做完，LLM 就能 7×24 产出候选，后面搭实盘链路时研究不停。

求职节点：

- **A1 完成**就能写进简历：基于 pi-durable 搭的交易研究 agent（崩溃恢复、预算审批、一处内核改动），MCP 服务、技能和评测数字，加上一份有结论的测量报告。
- **P1 完成**：能 7×24 自己做策略研究的系统，有费用、失败分布和晋级门通过率。
- **P3 跑满一两个月**：实盘收益曲线、延迟数字和事故记录。

## 14. 暂不做（以及什么时候加）

- **多进程、跨机传输**：等要跨机部署（比如不同地区各放一个交易所网关）或做热备时，再把对应线程拆成进程并选传输（Aeron 有原生 C++ 客户端，也可以用更简单的 TCP）。业务库与线程、传输无关，拆分只改 apps/trader 的装配代码。
- **生产默认忙等、绑核**：X2 只做实测。等分段延迟直方图证明延迟确实是交易的瓶颈时，再把生产配置改成忙等加绑核。内核旁路见 §10.3。
- **多个 strategy 线程**：等实测从 K 线收盘到全部 TargetWeights 发出的耗时明显变长时再加，按策略分到多个线程。
- **backtest 的 Python 绑定**：等需要在 notebook 里直接调用回测时，再用 nanobind 加；在那之前走命令行和列文件。
- **跨策略轧差、虚拟持仓**：等子账户数量不够用，或者手续费成为主要成本时再做。
- **订单簿级回测**：等出现依赖盘口微观结构的策略时再做（那时已经不是中低频了）。X3 录下的 L2 数据可以直接当原料。
- **链上 DEX 现货（Uniswap 等）**：需要单独的链上网关，处理 RPC、gas 和 MEV 保护，等永续这条线稳定之后再做。
- **自建时序库（QuestDB 等）**：等要长期存逐笔成交、订单簿或链上数据时再加，现在 Parquet 够用。
- **Polymarket 执行**：A1 达标才做。形态已定：agent 提案 → 人批准 → 交易机上的独立小程序下单，单独的钱包和小额资金，有单笔和总额上限。
- **MCP 的 HTTP 传输**：等要给别的机器或别人用时再加，那时要补身份验证。现在 stdio 加 SSH 够用。
- **多 agent、长期记忆、向量库、网页界面**：见 §8.1。
- **Postgres 存储后端**：见 §8.1 的 M2。
- **Telegram 指令机器人**：v1 用 qctl.sh 加 Grafana 告警就够了。

## 15. 待定

| 项 | 默认做法 |
|---|---|
| 首发交易所 | 币安 U 本位永续，第二家 Hyperliquid |
| 研究机规格 | A1 先开 2 vCPU、8 GB 的按需实例（非突发型）；P1 升到 8 vCPU 左右，再按实测的单个候选耗时和 LLM 出候选的速度调 |
| LLM 选哪家 | 默认 Claude；A1 用评测集比较两三个型号的精确率和费用后再定。换模型要重新核对锁箱是否还在它的训练截止日之后 |
| OpenEvolve 的费用怎么记进同一本账 | P1 先看它自带的用量记录够不够；不够就在本机加一个转发，所有模型调用从那里过 |
| 每日 LLM 预算 | A1 先定 10 美元，按实测调整；首次判断存量盘口的费用单列，跑之前由你确认 |
| 候选盘口的成交额门槛 | 先用 24 小时 1,000 美元，按实测的盘口数和费用调 |
| Polymarket 判断标准的三个数 | 200 美元、5 次、年化 20%，开跑前由你确认 |
| 起步资金规模 | 小资金，执行算法只用 passive_then_cross |
| WASM 相对原生的性能损耗 | 预期 K 线级策略可以忽略；P0 实测种子策略单次 `qs_on_bar` 的耗时，和本机原生版的基准对比 |
| 每个候选的编译耗时 | 预计几秒；P0 实测。太慢就跳过 cargo，直接调 rustc 并链接预编译好的 sdk |
| 币安合约行情 WS 地址 | 12-01 官方订单簿文档里的地址是 `wss://fstream.binance.com/public/stream`，路径带 `/public/`；接入时按当时的官方文档核对 |

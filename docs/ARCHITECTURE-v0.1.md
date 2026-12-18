# web3-quant 架构设计 v0.1

> 2026-11-28 初稿。目标：LLM 7×24 不断产出中低频策略，经自动筛选后由 C++ 实盘链路（行情、策略、风控、交易、监控）执行。进程间通信用 Aeron。

## 0. 已定决策

| # | 决策 | 理由 |
|---|---|---|
| D1 | **LLM 只在研究机上，不进下单链路** | LLM 负责写策略、跑回测；实盘只跑通过晋级门的编译产物，行为可复现、可回测 |
| D2 | **策略只输出目标仓位比例 [-1, 1]，不直接下单** | 仓位大小、下单、风控都在 trading-core 统一做；LLM 写的代码碰不到资金规模 |
| D3 | **策略用 C++ 写，编译成 .so；回测、模拟盘、实盘加载同一个 .so** | 三处是同一份二进制，用哈希校验，口径不会漂 |
| D4 | **业务逻辑做成与传输无关的库，进程只是 Aeron 外壳** | 回测把同一套库接到内存事件队列和模拟时钟上，单进程、确定性地运行 |
| D5 | **trading-core 是单线程确定性状态机** | 输入全部来自消息，时间也取自消息；把输入原样写进日志，就能逐条重放复现任何事故 |
| D6 | **交易所是持仓和订单的唯一真相** | 重启时先撤掉全部挂单，再拉快照重建状态，不持久化订单状态 |
| D7 | **v1 每个实盘策略独占一个子账户，不做跨策略轧差** | 风险隔离和盈亏归属都最简单；策略多到子账户不够用时再做虚拟持仓和轧差 |
| D8 | **v1 不用 Aeron Archive 和 Aeron Cluster** | 已核实（aeron-io/aeron，1.54.3）：Archive 服务端和 Cluster 只有 Java 实现，C 只有 Archive 客户端。v1 的录制由 trading-core 的输入日志和 md-recorder 负责；高可用靠「快速重启 + 对账 + 交易所死人开关」 |
| D9 | **Aeron 默认用退避空闲策略，不忙等、不绑核** | 中低频下延迟不是瓶颈，用 Aeron 主要图的是进程隔离和单写者模型。热路径仍按低延迟的规矩写（预分配、定点数、单写者），需要时再打开忙等和绑核 |

## 1. 部署形态

```
研究机（没有任何交易所 Key）
  llm-loop (OpenEvolve) ──▶ 断网沙箱里编译 ──▶ backtest CLI ──▶ 打分，反馈给模型
  晋级流水线 ──▶ registry (Postgres)：代码、.so、sha256、指标、阶段
        │
        │  交易机只拉 APPROVED 状态的 .so，校验哈希后加载
        ▼
交易机（Linux，AWS 东京，靠近 Binance / OKX / Bybit / Hyperliquid）
  aeronmd（C 媒体驱动，aeron:ipc，/dev/shm）
  md-gateway-<venue>   行情接入、归一化             → md
  md-recorder          行情落 Parquet                ← md
  strategy-host × N    一个进程一个策略              ← md, state     → targets
  trading-core         事前风控 + OMS + 执行算法     ← targets, exec, md, ops.cmd → orders.<venue>, state
  exec-gateway-<venue> 签名、限频、下单、回报        ← orders.<venue> → exec
  sim-exec             模拟盘成交（替换 exec-gateway）← orders.sim     → exec
  ops-bridge           指标、Postgres 落库           ← 所有流（只读）
  risk-guard           独立风控守护，直连交易所，不走 Aeron
  qctl                 运维命令行                    → ops.cmd
```

实盘和模拟盘的唯一区别：trading-core 把某个子账户的 `orders.<venue>` 路由给 exec-gateway 还是 sim-exec。

## 2. 消息与流

### 2.1 流（全部 `aeron:ipc`，以后跨机改成 `aeron:udp`）

| 流 | stream id | 发布方 | 订阅方 | 内容 |
|---|---|---|---|---|
| md | 1001 | md-gateway-* | strategy-host、trading-core、md-recorder、ops-bridge | Kline（只发已收盘的 1m）、Bbo、FundingMark、MdStatus |
| targets | 2001 | strategy-host | trading-core | TargetWeights{strategy_id, bar_close_ts, [instrument_id, weight]} |
| orders.binance / orders.hl / orders.sim | 3001 / 3002 / 3099 | trading-core | 对应的 exec-gateway 或 sim-exec | NewOrder、Cancel、CancelAll、QueryOrder、SnapshotRequest |
| exec | 4001 | exec-gateway-*、sim-exec | trading-core、ops-bridge | Ack、Reject、Fill、Canceled、OrderStatus、AccountSnapshot |
| state | 5001 | trading-core | strategy-host、ops-bridge | 每个策略的持仓比例、权益、风控状态（每秒发一次，变化时也发） |
| ops.cmd | 9001 | qctl | trading-core、strategy-host | Halt、ReduceOnly、Flatten、Resume、EnableStrategy、DisableStrategy |
| ops.metrics | 9002 | 所有进程 | ops-bridge | Heartbeat、计数器、延迟直方图 |

### 2.2 编码约定

- **SBE**：schema 放在 `schemas/messages.xml`，构建时由 sbe-tool（Java jar，只在构建期需要 JDK）生成 C++ 编解码代码。
- **价格和数量**：链路上一律用 int64 定点数，每个标的的小数位（price_exp / qty_exp）写在 refdata 里。只有交给策略的 Bar 用 double（只用来算信号），double 和定点数的互转在 strategy-host 和 trading-core 里做。
- **时间**：一律用 int64 纳秒（UTC）。行情消息同时带交易所时间 `exch_ts` 和本地收到时间 `recv_ts`。
- **标的**：`instrument_id` 是 int32，来自 refdata。每天启动时从交易所的 exchangeInfo 生成 `refdata.json`（包含 tick、lot、最小名义、合约乘数、费率），所有进程读同一份。
- **消息头**：msg_type、schema_version、publisher_id、publisher_seq。下游按 seq 检测丢消息。

## 3. 行情链路

**md-gateway-<venue>**：一家交易所一个进程，只发归一化后的消息。

- **只订阅 1m K 线**，更大周期由 sdk 用同一段代码从 1m 合成。历史数据也只需要存 1m。
- **只发已收盘的 K 线**（币安 kline 消息里 `x=true` 的那条）。策略永远只看已收盘的数据，这是回测和实盘口径一致的前提。
- **断线补数**：重连后先用 REST（币安是 `/fapi/v1/klines`）补齐断线期间缺的已收盘 K 线，按时间顺序发出，再切回实时；按 (instrument_id, open_time) 去重。下游看到的序列不能有洞，也不能有重复。
- **连接管理**：ping/pong 保活。币安单个连接 24 小时会被服务端断开，所以每 23 小时主动建好新连接、再切换过去。
- **陈旧检测**：给每个标的记最后更新时间。Bbo 超过 10 秒没更新，或者 K 线收盘后 5 秒还没到，就发 `MdStatus{stale}`；trading-core 对陈旧的标的只允许减仓。
- **首发交易所**：币安 U 本位永续（kline_1m、bookTicker、markPrice@1s）。第二家是 Hyperliquid（WS 的 candle、bbo、activeAssetCtx，资金费按小时结算）。

**md-recorder**：订阅 md，每小时按交易所写一个 Parquet 文件（用 Arrow C++）。有两个用途：研究机把它同步进数据湖；对齐测试要回放的就是这份录制（见 §7.3）。

## 4. 策略层

### 4.1 接口（LLM 只写这一层）

```cpp
// libs/sdk/strategy.hpp
struct StrategySpec {
  std::vector<InstrumentId> instruments;
  int bar_minutes;          // 1/5/15/60…，由 sdk 从 1m 合成
  int warmup_bars;          // 启动时先喂这么多根历史 K 线
};

class Context {             // 只读视图；回测时是模拟时钟，实盘时是事件时间
 public:
  const BarSeries& bars(InstrumentId) const;      // 已收盘 K 线，可按下标回看
  double funding_rate(InstrumentId) const;
  double position_weight(InstrumentId) const;     // 当前实际持仓占本策略资金的比例
  int64_t now_ns() const;
};

class Strategy {
 public:
  virtual ~Strategy() = default;
  virtual StrategySpec spec() const = 0;
  virtual void on_bar(const Context&, Targets& out) = 0;   // 写入目标比例 [-1, 1]
};

extern "C" Strategy* create_strategy();   // .so 的唯一导出
```

sdk 自带常用指标（EMA、SMA、ATR、RSI、布林带、滚动 z-score、滚动分位、相关性），全部是增量计算。这样 LLM 写出来的策略通常不超过 100 行。

### 4.2 约束

- 策略拿不到系统时间、文件和网络：编译时只给 sdk 头文件，研究侧在断网沙箱里编译和运行。
- 策略只输出目标比例。资金额度、杠杆上限、挂在哪个子账户，都由 trading-core 的配置决定。
- **strategy-host 一个进程只加载一个策略**，策略崩溃只影响它自己。启动时先从 md-recorder 的 Parquet（不够就走 REST）取历史 K 线喂完预热，再接实时数据。
- TargetWeights 带 `bar_close_ts`。trading-core 只认每个策略最新的一条，晚于一根 K 线周期才到的就丢弃并告警。

## 5. 交易链路

### 5.1 trading-core（事前风控 + OMS + 执行算法）

**确定性**：输入只有 targets、exec、md（Bbo / MdStatus）、ops.cmd，外加由轮询循环产生的 TimerTick 事件。每条输入原样追加到本地日志文件（长度前缀 + SBE 帧），拿这份日志离线重放可以逐条复现状态。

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

### 5.2 exec-gateway-<venue>

- 一家交易所一个进程。**交易所 Key 只存在于这个进程和 risk-guard**，配置文件权限 600。
- **签名**：币安用 HMAC-SHA256。Hyperliquid 是先把 action 做 msgpack，再算 keccak256，最后用 secp256k1 签名；签名用的是 API 钱包（能下单、不能提币）。签名实现照官方 Python SDK 移植，并用 SDK 生成测试向量做单测。
- **限频**：按交易所的权重规则做令牌桶，超限就排队，不丢单。
- **回报**：私有 WS（币安是 listenKey 用户流，Hyperliquid 是 orderUpdates + userFills）归一化成 exec 消息；断线后按 clOrdId 补查订单状态。
- **死人开关**：定期续期交易所侧的「超时自动撤单」，网关挂了交易所会自己撤单。各家对应的接口：币安 U 本位 countdownCancelAll、OKX cancel-all-after、Hyperliquid scheduleCancel、Bybit DCP。接入时逐家核对细节。

### 5.3 sim-exec

消息接口和 exec-gateway 完全一样，成交由 `libs/sim`（和回测共用）按实时 Bbo 撮合。模拟盘就是把整条实盘链路的最后一跳换成它。

## 6. 风控

### 6.1 四层

| 层 | 在哪 | 规则 | 触发后 |
|---|---|---|---|
| 1 事前（每笔单同步检查） | trading-core 调用 risk-lib 纯函数 | 标的白名单；单笔最大名义和数量；价格带（限价偏离标记价超过 X%）；成交后的预计仓位不超过策略、标的、账户三级上限；杠杆上限；下单频率（策略级和交易所级）；行情陈旧时只许减仓；检查策略当前状态 | 拒单并计数；连续拒单 N 次，该策略切 REDUCE_ONLY |
| 2 实时（每个事件，或每秒一次） | trading-core | 策略当日亏损；从峰值的回撤；账户保证金率和距强平的距离；对账差异；订单 Unknown 超时；心跳丢失 | 按严重程度切 REDUCE_ONLY、HALTED 或 FLATTEN |
| 3 独立守护 | risk-guard（独立进程，独立 Key，可交易不可提币，不经过 Aeron） | 直接查交易所：权益较当日开始时的跌幅；总敞口；持仓标的是否都在白名单内 | 绕过 trading-core 直接撤单、平仓并告警，用来防 trading-core 自身的 bug |
| 4 交易所侧 | 交易所配置 | 子账户隔离；Key 不开提币、绑定 IP；Hyperliquid 用 API 钱包；死人开关 | 被动生效 |

示例阈值（写在配置里，按策略单独覆盖）：策略当日亏损 3% 切 REDUCE_ONLY，回撤 10% 切 HALTED；账户当日亏损 5% 由 risk-guard 执行 FLATTEN。

### 6.2 熔断状态

```
ACTIVE → REDUCE_ONLY → HALTED（撤掉所有挂单，不开新单）→ FLATTEN（撤单并立即平仓）
```

- 作用范围有四级：策略、子账户、交易所、全局。一个订单同时落在几个范围里时，取最严的那个状态。
- **降级自动，恢复只能人工**（`qctl resume`）。

## 7. 回测与模拟盘

### 7.1 backtest（单进程、单线程、确定性）

- 链接同一套 sdk、oms-lib、risk-lib、sim 库；传输换成内存事件队列，时钟换成模拟时钟。
- 数据来自 Parquet：1m K 线、资金费率，可选 bookTicker 采样。
- 命令行：`backtest --strategy x.so --data <dir> --from --to --capital --fee-mult --slip-mult --out result.json`
- 输出：年化收益、夏普、索提诺、最大回撤、换手、手续费占比、按年和按月的拆分、交易笔数，权益曲线另存一份 Parquet。

### 7.2 成交模型（libs/sim，回测和 sim-exec 共用）

- **主动单**：在下一根 1m K 线的开盘价上加减滑点（按标的流动性分档，默认 2–5 bps），收 taker 费。
- **挂单**：只有价格被穿过才算成交（买单要求 low 严格小于挂单价），收 maker 费。只有 K 线时，盘口近似取 close ± 半个价差。
- **资金费**：在交易所的结算时刻按持仓计费（币安 8 小时一次，Hyperliquid 每小时一次）。

### 7.3 对齐测试（最重要的验收）

模拟盘跑一天，再用 md-recorder 录下的同一天行情跑一遍回测。两边**每根 K 线的目标仓位必须逐条一致**；订单和成交上的差异只能来自成交模型。这条不过，回测结果就不可信。

## 8. LLM 研究闭环

- **OpenEvolve** 跑在研究机上。初始程序是一个种子策略 `.cpp`，用 EVOLVE-BLOCK 标出允许 LLM 修改的区域。
- **evaluator.py**：在 Docker 断网沙箱里编译，然后在训练段上做 walk-forward 回测，返回分数。编译错误、超时、崩溃都记 0 分，并把错误信息反馈给模型。
- **分数** = 各折样本内夏普的下分位数（不用均值）− 换手惩罚 − 代码复杂度惩罚；交易笔数低于下限的直接 0 分。
- **锁箱数据**：最近 6 个月的数据循环里永远看不到，而且这段必须落在所用模型的训练截止日之后（LLM 见过截止日之前的行情）。
- **晋级门**（在循环之外跑批处理；除最后一步人工批准外，全部自动）：
  1. CANDIDATE：循环分数过线就入库，存代码、哈希、参数和指标。
  2. 稳健性：手续费和滑点都乘 2 后收益仍为正；参数各自扰动 ±20% 不崩；去掉最赚钱的 5% 交易后仍为正。
  3. 锁箱：锁箱段夏普不低于阈值，并按候选总数做 deflated Sharpe 修正。
  4. 去重：与已上线和已入选策略的日收益相关系数低于 0.7。
  5. PAPER：模拟盘至少跑 2 周，和同期回测的偏差在阈值内。
  6. 人工批准 → LIVE_SMALL（小资金）→ 观察一段时间 → LIVE。
- **产物**：研究机用 Linux Docker 镜像编译 .so（和交易机同一平台），registry 存 .so 和 sha256。

## 9. 监控与运维

- 每个进程每秒往 ops.metrics 发心跳和计数器。ops-bridge 把它们汇总成 Prometheus 指标，同时读取 Aeron 自带的计数器（背压、丢包、发布位置）。
- **Grafana** 做看板，告警用 Grafana 自带的告警功能直接推 Telegram，不自己写告警代码。
- **必须告警的情况**：任一进程心跳丢失超过 5 秒；行情陈旧；对账出现差异；熔断状态变化；拒单率超阈值；出现 Unknown 订单；exec-gateway 重连；权益跌幅超阈值。
- **延迟**：记录 md 的 `recv_ts` 到订单发出之间的耗时直方图，即使是中低频也要量，作为以后优化的基线。
- **落库**：成交、订单和每日权益由 ops-bridge 写入 Postgres，供 Grafana 展示，也供研究侧比对实盘和回测。
- **qctl**：`qctl halt|reduce-only|flatten|resume --scope strategy:<id>|account:<id>|venue:<venue>|all`，登录交易机执行。
- **日志**：spdlog 异步模式，每个进程单独一个文件。

## 10. 技术选型

| 用途 | 选择 |
|---|---|
| 语言 / 构建 | C++20、CMake、vcpkg、GoogleTest |
| 进程间通信 | Aeron 1.54（C 媒体驱动 aeronmd + C++ Wrapper 客户端） |
| 消息编码 | SBE |
| 交易所 HTTP / WebSocket | Boost.Beast + Boost.Asio + OpenSSL |
| JSON | simdjson |
| 签名 | OpenSSL（HMAC）；libsecp256k1 + keccak + msgpack-c（Hyperliquid） |
| 行情与研究数据 | Apache Arrow / Parquet（C++ 和 Python 共用） |
| 日志 / 指标 | spdlog；prometheus-cpp（只有 ops-bridge 用） |
| 存储 | Postgres（registry、成交记录） |
| 研究侧 | Python：OpenEvolve、polars、数据下载脚本 |
| 部署 | Linux（AWS 东京），systemd 管理进程，aeronmd 最先启动 |

## 11. 目录结构

```
web3-quant/
  CMakeLists.txt  vcpkg.json
  schemas/messages.xml           SBE 消息定义
  libs/
    core/      时钟接口、定点数、refdata、instrument_id
    bus/       Aeron 发布订阅和轮询循环的薄封装，SBE 编解码
    md/        行情归一化、K 线合成、去重、陈旧检测（与传输无关）
    sdk/       策略接口 + 指标库（LLM 只写这一层）
    oms/       目标仓位→订单、订单状态机、持仓（纯函数 + 显式状态）
    risk/      事前检查、实时规则、熔断状态（纯函数）
    sim/       成交模型
    venues/    binance/ hyperliquid/：REST、WS、签名、限频
  apps/
    md-gateway/  md-recorder/  strategy-host/  trading-core/
    exec-gateway/  sim-exec/  backtest/  ops-bridge/  risk-guard/  qctl/
  research/    Python：数据下载、OpenEvolve 评估器、晋级流水线、registry 读写
  deploy/      systemd unit、aeronmd 配置、Grafana 看板
  docs/ARCHITECTURE.md
```

## 12. 分阶段计划

| 阶段 | 内容 | 完成标准 |
|---|---|---|
| P0 数据 + 回测 | core、sdk、sim、oms、risk（事前部分）、backtest；Python 下载币安永续 1m K 线和资金费率；手写一个种子策略 | 同样的输入跑两次，结果逐字节一致；手算的小样例对得上 |
| P1 LLM 闭环 | OpenEvolve 评估器、registry、晋级门 1–4 | 无人值守连续跑 72 小时，候选持续入库，单个候选出错不中断循环 |
| P2 模拟盘链路 | bus、md-gateway（币安）、md-recorder、strategy-host、trading-core、sim-exec、ops-bridge、Grafana、qctl | 对齐测试通过；拔网线、杀进程、交易所断连三类演练都能自动恢复 |
| P3 小资金实盘 | exec-gateway（币安）、risk-guard、死人开关、晋级门 5–6 | 每条风控规则都有演练记录；对账连续 7 天零差异 |
| P4 扩展 | Hyperliquid，再加 OKX / Bybit；TWAP；跨策略轧差；热备 | 按需求来 |

P1 做完 LLM 就能开始 7×24 跑，后面搭实盘链路的同时研究一直不停。

## 13. 暂不做（以及什么时候加）

- **Aeron Archive / Cluster**：等需要远程回放或主备切换时再加。代价是交易机要跑 JVM。
- **忙等、绑核、内核旁路**：等实测的延迟直方图证明延迟确实是瓶颈时再上。
- **跨策略轧差、虚拟持仓**：等子账户数量不够用，或者手续费成为主要成本时再做。
- **订单簿级回测**：等出现依赖盘口微观结构的策略时再做（那时已经不是中低频了）。
- **链上 DEX 现货（Uniswap 等）**：需要单独的 chain-gateway，处理 RPC、gas 和 MEV 保护，等永续这条线稳定之后再做。
- **自建时序库（QuestDB 等）**：等要存逐笔成交、订单簿或链上数据时再加，现在 Parquet 够用。
- **Telegram 指令机器人**：v1 用 qctl 加 Grafana 告警就够了。

## 14. 待定

| 项 | 默认做法 |
|---|---|
| 首发交易所 | 币安 U 本位永续，第二家 Hyperliquid |
| 研究机放在哪 | 先用本机 Mac 跑 OpenEvolve，编译放在 Linux Docker 里 |
| 起步资金规模 | 小资金，执行算法只用 passive_then_cross |

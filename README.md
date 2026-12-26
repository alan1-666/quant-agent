# web3-quant

一个人用的量化系统，在加密货币交易所上交易，从研究策略到下单都在这个仓库里，策略源码也公开。

- **AI 研究员**：模型提想法、写策略、跑回测，还有一个进化循环反复改写策略。模型写的代码只在沙箱里跑，碰不到网络、文件和交易所的 Key。
- **晋级门**：用程序筛掉「回测好看、其实是碰巧」的策略。留到最后的，要人看过源码、用自己的私钥签名，才进得了实盘账户。
- **C++ 引擎**：回测、模拟盘、实盘共用同一份风控和订单代码。交易三个场所：币安 U 本位永续、Hyperliquid 永续、Arbitrum 上的 Uniswap v3 现货。

```mermaid
flowchart LR
    subgraph R["研究机：写策略、验策略，没有交易所的 Key"]
        A["agent、进化循环"] -->|"Rust 源码"| B["编成 wasm，存进登记库"]
        B --> C["C++ 回测"]
        C -->|"成绩、报错"| A
        C --> D["晋级门 1 到 4"]
    end
    subgraph T["交易机：跑策略"]
        E["trader<br/>沙箱、风控、订单"]
        F["risk_guard<br/>单独的进程，自己查交易所"]
    end
    X["币安永续<br/>Hyperliquid 永续<br/>Uniswap v3 现货"]
    H["人<br/>先放进模拟盘<br/>满 14 天、和回测对得上<br/>再签名进实盘"]
    D --> H --> E
    E <-->|"行情、下单"| X
    F -->|"越线就撤单、平仓"| X
```

## 现在做到哪（2026-12-24）

代码写完了，在本机测过。**没在交易机上跑过，没用过真钱，没跑过真的模型。**

| 部分 | 现状 |
|---|---|
| 回测 | 三个场所都用真实历史数据跑过，其中 Hyperliquid 的价格和成交量借币安的，误差量过。三年 1 分钟线约 0.3 秒（在 Mac 上） |
| 研究 | agent、进化循环、晋级门能走通，模型是本机的假服务。第一批 10 个策略先登记规则再跑，都没过第二道门，**现在没有能上线的策略** |
| 模拟盘 | 接三家真实的公开行情跑过两次，各一小时，对账没有差额，录下的输入重放出来逐条一致。还没有连续跑满 14 天 |
| 实盘 | 下单、撤单、守护进程平仓只对着本机的假交易所、假链测过，测试网也没连过 |
| 交易机的部署、看板、告警 | 写完了，在 Mac 上演练过，没在真机上装过 |
| 已经在跑的 | 一台研究机，录 Hyperliquid 的分钟线，12-25 起加上它的股票区，12-26 起再加两家股票合约的盘口。Uniswap 池子的历史事件只拉了一部分就停了：公共网关 12-24 起要密钥 |

每一步的现状见[开发流程](docs/DEVELOPMENT.md)。

## 接下来：股票合约（2026-12-25 定的，写完的有行情的录制和下载、标的对照表、分红拆股表，回测也认得分红和拆股了）

加密货币交易所今年上了几百只股票的永续合约。股票会分红、会拆股、会休市，各家的处理办法又不一样，规则写在公告和帮助页里。接下来做三件事：

- **读公告的 agent**：从公告里抽出「哪只股票、什么时候、分多少、这家怎么处理」。对不对，先拿交易所的实际结算来判，结算里没有的才由人标。
- **用正股几十年的日线研究策略**，合约只负责执行：现在卡住策略的，是历史太短。
- **两家交易所对冲，只记纸面**：币安让空头把分红付给多头，Hyperliquid 不管，看着有差可赚。12-25 把近 100 天的 19 次全算了一遍，付完成本，去掉最赚的那一天，平均约等于零。所以先登记规则、接着记（[规则和预测](docs/research/events-01.md)），代码等有了结果再说。

实测的数字和毛病在[这里](docs/research/stock-perps-2026-12.md)，设计在[架构文档 §17](docs/ARCHITECTURE.md#17-股票合约v09)。

几处可以先看的：

- **Uniswap 的成交模型和链上逐位相等**：拿 196,123 笔不跨价位的真实交易重放，价格和数量没有一位不同（[讲解](docs/notes/amm.md)）。
- **同一份输入，Mac 和 Linux 上的回测结果逐字节相同**，靠什么做到、怎么守住（[讲解](docs/notes/determinism.md)）。
- **研究机整台被攻破，没签过名的策略也进不了实盘**：交易机自己验签，签的内容里有编好的那份策略的哈希（[讲解](docs/notes/approval.md)）。
- **仓位被别人动了，怎么发现、怎么停**：对账、重启接管、四级熔断（[讲解](docs/notes/risk-runtime.md)）。
- **核心线程热身以后不再分配内存**，怎么量出来的（[记录](docs/perf/x5-zero-alloc.md)）。

## 要装什么

| | 说明 |
|---|---|
| [uv](https://docs.astral.sh/uv/) | Python 和依赖都由它装 |
| CMake 3.25 以上、Ninja、clang | Mac 用系统自带的 clang。C++ 的依赖第一次配置时自动下载，版本和校验值写死了 |
| Rust，用 rustup 装 | 版本和 wasm 目标写在 `rust-toolchain.toml` 里，第一次用时自动装 |
| OpenSSL 3 | Mac：`brew install openssl@3`；Ubuntu：`apt install libssl-dev` |
| Node 24 | agent 和 `check.sh` 要。只跑回测不用 |
| Postgres 17 | 登记库、agent 和 `check.sh` 要。只跑回测不用 |

Postgres 用什么装都行，比如（docker 这一行没有实际走过）：

```bash
docker run -d --name quant-pg -e POSTGRES_PASSWORD=<密码> -p 127.0.0.1:5432:5432 postgres:17
export QUANT_DATABASE_URL=postgresql://postgres:<密码>@127.0.0.1:5432/postgres
```

## 从零跑通一次回测

不要任何 Key。先取三个月 BTC 行情，约 5 MB，都放在 `data/` 下，不进仓库：

```bash
mkdir -p data && curl -fo data/exchangeInfo.json https://fapi.binance.com/fapi/v1/exchangeInfo
uv run python -m research.data.binance refdata --exchange-info data/exchangeInfo.json
uv run python -m research.data.binance download --symbol BTCUSDT --from 2026-09 --to 2026-11
uv run python -m research.data.binance settle --symbol BTCUSDT --from 2026-09 --to 2026-11
uv run python -m research.data.binance convert --symbol BTCUSDT --from 2026-09 --to 2026-11
```

再编策略和回测程序，跑：

```bash
scripts/build_strategy.sh
cmake --preset release && cmake --build --preset release --target backtest
build/release/apps/backtest/backtest --data data/col --refdata data/refdata.json --out runs/seed \
    --strategy target/wasm32-unknown-unknown/release/strategy_module.wasm
```

应该看到 131,040 根 K 线，总收益 11.70%，夏普 1.55，最大回撤 −14.47%，成交 661 笔。这个策略只用来走通流程，拉长到三年并不好，见[回测讲解](docs/notes/backtest.md)。

2026-12-24 照着走过一遍，但是没有重新联网下载：行情（`curl`、`download`、`settle` 三步）用的是之前下好的同一批文件，C++、Rust、Python 的依赖用的是本机已有的。币安的接口在有些地区连不上。

交易进程也不用 Key 就能起，样例配置是三家的公开行情加模拟账户。怎么放策略进去见[交易进程](docs/notes/trader.md)：

```bash
cmake --build --preset release --target trader
build/release/apps/trader/trader --config config/trader.example.json --check    # 只检查配置，去掉 --check 就连上行情开始跑
```

## 检查

提交前跑 `./check.sh`，加 `quick` 跳过 asan 和 tsan。顺序是：缺什么工具 → 取依赖 → 格式 → C++ release 和测试 → 编策略 → Python 测试 → C++ 的 asan、tsan → Rust → agent。Python 的端到端测试用的就是刚编好的程序，所以排在 C++ 后面。

CI 在 Linux 上编译，跑同一套测试，C++ 固定用 Ubuntu 24.04。两边不一样的地方：

- **一般只有 CI 才有**：只在 Linux 上编的测试（比如绑核）；还有 `systemd-analyze verify`、shellcheck、promtool，这三样本机装了也会跑。
- **只有本机才有**：要真实行情的测试。`data/` 里没有行情就跳过，CI 上总是跳过。

## 代码和讲解

每个模块一页讲解：解决什么问题、怎么取舍、踩过什么坑、怎么验证的。

| | 代码 | 讲解 |
|---|---|---|
| 总的 | | [架构](docs/ARCHITECTURE.md)、[开发流程和进度](docs/DEVELOPMENT.md) |
| 行情数据 | `research/data`、`research/chain`、`research/stocks`、`research/events` | [币安历史](docs/notes/data.md)、[多币种](docs/notes/multicoin.md)、[Hyperliquid 录制](docs/notes/hyperliquid-record.md)、[盘口快照](docs/notes/book-record.md)、[股票标的和时段](docs/notes/stocks.md)、[分红和拆股](docs/notes/corp-actions.md)、[链上事件](docs/notes/chain-indexer.md)、[池子转 K 线](docs/notes/chain-bars.md) |
| 策略 | `sdk`、`strategies`、`libs/wasm` | [SDK](docs/notes/sdk.md)、[沙箱](docs/notes/wasm.md)、[第一批策略](docs/research/batch-01.md)、[第二批策略](docs/research/batch-02.md)、[股票合约实测](docs/research/stock-perps-2026-12.md)、[分红事件登记](docs/research/events-01.md) |
| 回测 | `apps/backtest`、`libs/sim` | [回测程序](docs/notes/backtest.md)、[成交模型和账本](docs/notes/sim.md)、[Uniswap 成交模型](docs/notes/amm.md)、[Hyperliquid 借用行情的误差](docs/notes/hyperliquid-backtest.md)、[确定性](docs/notes/determinism.md)、[重放和对齐](docs/notes/replay-align.md) |
| 研究 | `agent`、`research` | [登记库](docs/notes/registry.md)、[MCP 服务](docs/notes/mcp-server.md)、[harness](docs/notes/harness.md)、[预算](docs/notes/harness-m1.md)、[技能和评测](docs/notes/evals.md)、[进化循环](docs/notes/evolve.md)、[晋级门](docs/notes/gates.md)、[批准和降级](docs/notes/approval.md) |
| 交易 | `apps/trader`、`apps/risk_guard`、`libs/oms`、`libs/risk` | [交易进程](docs/notes/trader.md)、[风控和订单](docs/notes/oms.md)、[对账和熔断](docs/notes/risk-runtime.md)、[守护进程](docs/notes/risk-guard.md) |
| 场所 | `libs/venues`、`libs/evm`、`libs/net` | [币安](docs/notes/binance.md)、[Hyperliquid](docs/notes/hyperliquid-gateway.md)、[Uniswap](docs/notes/uniswap-gateway.md)、[以太坊编码和签名](docs/notes/evm.md)、[网络](docs/notes/net.md) |
| 底层和性能 | `libs/core`、`libs/md`、`apps/mdbench`、`bench` | [定点数和列文件](docs/notes/core.md)、[线程间的队列](docs/notes/core-rt.md)、[行情整理](docs/notes/md.md)、[性能工具](docs/notes/mdbench.md)、[性能记录](docs/perf/README.md) |
| 运维 | `deploy` | [交易机](docs/notes/trade-host.md)、[研究机](docs/notes/research-ops.md)、[研究机记录](docs/notes/research-host.md) |
| 别的 | | [读书笔记](docs/notes/chan-quantitative-trading.md)；做完停掉的 Polymarket：[采集](docs/notes/poly-collect.md)、[套利](docs/notes/poly-arb.md) |

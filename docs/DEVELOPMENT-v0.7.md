# web3-quant 开发流程

> 配合 `docs/ARCHITECTURE.md`（v0.7）。2026-12-18 更新：只做币安永续一条线，Polymarket 测量做完后停掉；阶段顺序改为 P0 → A1 → P1 → P2 → P3。旧版在 `docs/DEVELOPMENT-v0.4.md` 到 `docs/DEVELOPMENT-v0.6.md`。
>
> 两个目标同时要满足：系统能跑起来，并用数据说明赚不赚钱；项目能撑起求职，主线是金融交易方向的 AI agent，辅线是 C++ 低延迟交易系统。代码由 Claude 写，你要做到的是：每个模块的业务逻辑、设计取舍和实现细节都讲得清楚，经得住面试追问。
>
> 不复制、不参照任何公司项目的代码和内部文档。

## 1. 分工

原则：代码全部由 Claude 写，系统尽早跑起来；你负责方向、业务决策和验收，并且把每个模块吃透到能在面试里讲清楚。

| 谁 | 做什么 |
|---|---|
| Claude | 全部代码：工程骨架和 CI；`agent/` 下的 harness（基于 pi-durable）、MCP 服务、技能和评测脚本；C++ 的 libs 和 apps（core、oms、risk、md、venues、wasm、sim、trader、backtest、risk-guard、mdbench）；Rust 的 sdk、模板和种子策略；`research/` 下全部 Python；部署、监控和运维脚本；fuzz、基准和练习项 X1–X6 的实验 |
| Claude（每个模块写完） | 自审（正确性、未定义行为、对象生命周期、内存序、内存分配）；写一页讲解 `docs/notes/<模块>.md`：业务上解决什么问题、整体流程、关键设计取舍和放弃的方案、踩过的坑、性能数字、5–8 个面试追问及参考答案 |
| 你 | 定方向和优先级；业务决策（交易所、品种、风控阈值、晋级门阈值、上线与下线）；读讲解、对着代码提问，直到能不看文档讲清楚；**确认评测集的参考策略和标准答案**；批准或驳回提案（批准用的私钥只在你的 Mac 上）；验收每个阶段；操作 LLM 和交易所的 Key、资金和云主机账单 |

**模块的「讲得清」标准**：不看代码和文档，能讲清这个模块解决什么问题、数据怎么流、为什么这样设计（和其他做法比）、出过什么问题、怎么验证它是对的；讲解文档里的追问都能答上来。做不到就算这个模块没验收完。

## 2. 环境

- **开发机（Mac）**：Apple 自带的 clang、CMake + Ninja、rustup（版本和 wasm 目标由 `rust-toolchain.toml` 锁定）。Homebrew 的 LLVM 等做 fuzz 时再装（Apple 的 clang 不带 libFuzzer），vcpkg 等 P2 再装、Python 用 uv 管理、Node ≥ 22.19（跑 harness）。
- **CI**：GitHub Actions 的 Linux x86-64 runner。仓库是公开的，所以密码、IP、Key 一律不进仓库。
- **研究机**：现有一台 2 核 8 GB 的 VPS，放 Postgres、数据和看板，记录见 `docs/notes/research-host.md`。跑 agent、编译和运行模型写的策略另用一台，A1 时准备。两台都只放 LLM 的 API Key，不放交易所 Key。
- **交易机**：P2 开始需要，AWS 东京的 Linux x86-64，长期开着。链路延迟数字在这台上测。
- **交易所**：子账户和 API Key 由你自己建。Key 只放交易机上权限 600 的文件里，不进仓库、不进对话。下单先在币安合约测试网跑通，再上小资金。

## 3. 仓库和提交

- git 仓库已建（12-18），远程是 GitHub 上的 `alan1-666/quant-agent`（公开）。
- main 一条主干，不开长期分支。一个模块拆成一串小提交，每次提交前本地单测要过。
- 推送到 GitHub 由你决定。
- 每个阶段验收通过后打 tag：`a1`、`p0`、`p1`……

## 4. 每个模块的开发循环

1. **接口先行**：Claude 先写接口和不变式（C++ 是头文件，Python 是类型和文档字符串），你过一眼，业务上不对的当场改。
2. **测试先行**：C++ 用 GoogleTest，Python 用 pytest，覆盖正常路径、边界、故障（断线、乱序、重复、超时）。
3. **实现**：Claude 写。
4. **本地检查**：C++ 跑单测 → ASan + UBSan，多线程模块再跑 TSan，解析器加 fuzz；Python 跑 pytest 和 ruff；涉及提示词的改动再跑一遍评测，和上一版并排看。
5. **自审和讲解**：Claude 自审，然后写 `docs/notes/<模块>.md`（内容见 §1）。
6. **你过一遍**：读讲解、对着代码提问；问答补进讲解文档。能按 §1 的标准讲清楚才进下一个模块。
7. **性能**：有性能目标的模块跑 Google Benchmark，基线记进 `docs/perf/`。
8. **提交**：本地提交；Mellos 图上对应的节点改成 done，并写上证据（例如「单测 23 条通过，TSan 干净，讲解已过」）。

## 5. 各阶段顺序

一次只推进一个阶段。

### 已完成和已停止的（2026-12-18）

| 步骤 | 状态 |
|---|---|
| 仓库、`pyproject.toml`（uv）、ruff、pytest、CI | 完成 |
| 研究机初始化：用户 `quant`、Postgres、部署脚本 | 完成，见 `docs/notes/research-host.md` |
| Polymarket 采集、订单簿重建、机会计算、同事件梯子 | 做完后停止，服务已停。结论见架构文档 §8.6 |
| Polymarket 跨事件关系、`poly-arb` 技能 | 不做了 |

### P0 数据 + 回测

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 0.1 | CMake、cargo workspace、CI 加上 C++ 和 Rust、clang-format | Claude | **完成（12-18）**：Mac 上 `./check.sh` 全过；CI 在 Linux 上六个任务全过。CI 按目录拆成 `python.yml`、`rust.yml`、`cpp.yml`，只跑和改动相关的；只改文档不触发。克隆后执行一次 `git config core.hooksPath .githooks`，启用「工作区不干净不让推」的钩子。GoogleTest 先用 FetchContent，vcpkg 等 P2 用到 Boost 时再引入 |
| 0.2 | `libs/core`：定点数、列文件 mmap 读写 | Claude | **完成（12-18）**：24 条测试在三种构建下全过，讲解见 `docs/notes/core.md`。品种信息、消息结构体、时钟接口挪到 0.5 和 0.6，和第一个用它们的模块一起写 |
| 0.3 | `sdk` + `strategies/template` + 种子策略 | Claude | `cargo test` 通过；编出的 .wasm 导入表为空。**完成（12-18）**：19 条测试通过，模块无导入，wasmtime 实际加载后结果与本机逐位一致；讲解 `docs/notes/sdk.md`。`abi.h` 挪到 0.4 |
| 0.4 | `libs/wasm`：加载检查、fuel、内存上限、读 panic 信息 | Claude | 故意写越界、死循环、带导入的模块，各自按预期被拒绝或 trap。**完成（12-18）**：18 条测试在三种构建下全过，种子策略经 C++ 宿主的结果与 Rust 本机逐位一致；讲解 `docs/notes/wasm.md` |
| 0.5 | `libs/sim`，以及它要用的品种信息（refdata）和时钟接口 | Claude | 单测覆盖架构文档 §7.2 的每条规则。**完成（12-18）**：20 条测试在三种构建下全过，手续费用 Python Decimal 独立对照，账本守恒；讲解 `docs/notes/sim.md`。时钟接口挪到 0.6 |
| 0.6 | `libs/risk`（事前部分）、`libs/oms`，以及它们之间传递的消息结构体 | Claude | 单测覆盖 §5.1、§6.1 第 1 层的每条规则和订单状态机的每条边。**完成（12-18）**：risk 15 条、状态机 64 种组合全核对、oms 22 条、接成交模型的端到端 1 条，三种构建全过；讲解 `docs/notes/oms.md`。时钟接口、线程间的消息结构体、对账和重启恢复属于 P2 的交易进程 |
| 0.7 | Python 数据下载：币安永续 1m K 线、资金费率 → Parquet，再转成 backtest 用的列文件 | Claude | 和 REST 抽查一致，没有洞、没有重复；Parquet 和列文件逐行对得上。**完成（12-18）**：BTCUSDT 三个月实测 131,040 根 K 线、273 条资金费，和 REST 抽查全部一致；Python 写、C++ 读的互通测试；同时生成 refdata.json；讲解 `docs/notes/data.md` |
| 0.8 | `apps/backtest` | Claude | 跑通种子策略，输出 result.json 和权益曲线。**完成（12-18）**：BTCUSDT 近三年 153 万根 K 线跑通，输出 result.json、权益曲线、成交明细；账本能用成交明细重算、两次运行逐字节相同；C++ 共 114 条测试；讲解 `docs/notes/backtest.md`。重放模式放到 P2 |
| 0.9 | 确定性验收 | 一起 | 两次运行逐字节一致；Mac 和 Linux 逐字节一致；手算的小样例对得上。**完成（12-19）**：三条都通过。跨平台基准值在 Mac（arm64）和 Linux（x86-64）各三种构建下完全一致；讲解 `docs/notes/determinism.md` |
| 0.10 | 回测吞吐基线 | Claude | 第一页 `docs/perf` 记录：每秒处理的 K 线条数、火焰图。**完成（12-19）**：每秒约 145 万根（三年 BTC 约 1 秒）；92% 的时间在调用策略，其中策略代码只占约 2%；沙箱里每次调用约 635 纳秒，本机 22 纳秒；记录在 `docs/perf/0001-backtest-baseline.md` |

### A1 Agent

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| A1.1 | 第二台研究机：系统用户、Node、Rust、编译用的隔离用户 | Claude 配置（机器和 LLM 的 Key 由你准备） | 编译用户读不到 Key 和数据，也不能联网 |
| A1.2 | registry 表结构；编译隔离（源码检查、单独的系统用户） | Claude | 能存代码、.wasm、sha256、指标、阶段；策略里写 `include_str!` 读密钥文件或锁箱行情，两道防线各自单独都能拦住。**部分完成（12-19，本机）**：表结构、按内容去重、源码检查、离线编译都有测试；第二道防线（单独的系统用户、不能联网）要等 A1.1 的研究机，还没做。讲解见 `docs/notes/registry.md` |
| A1.3 | MCP 服务：`list_datasets`、`submit_candidate`、`start_backtest`、`get_job`、`list_candidates`、`get_candidate`、`read_artifact`、`propose_review` | Claude | Claude Code 能连上并完成一次「提交策略、回测、看结果」；同样内容提交两次只有一条记录；回测锁箱日期被服务端拒绝。**完成（12-19，本机）**：八个工具、20 条测试；用官方 stdio 客户端跑通「提交、回测、看结果、提案」。已登记进 Claude Code 并显示已连接；让它实际调一遍工具还没做成（命令行登录过期）。讲解见 `docs/notes/mcp-server.md` |
| A1.4 | harness：MCP 接入、白名单、预算门、技能加载、命令行、导出 | Claude | 用本地假模型测试：模型只看得到白名单里的工具；工具执行中强杀，重开后自动跑完、提交只有一条；超预算停下，进程退出后再批准能接着跑；导出两次，费用不重复。**完成（12-19，本机）**：`agent/src/` 约 350 行，六条测试（白名单、预算门、强杀恢复、连续失败、导出、接真实 MCP 服务）。只接了 OpenAI 兼容接口，真实模型等 API Key；每日总预算并到 A1.6。讲解见 `docs/notes/harness.md` |
| A1.5 | `strategy-research` 技能；评测集（30 个想法的参考策略、20 个任务） | Claude 写，你确认参考策略和标准答案 | 说一个想法，agent 能写出策略、跑完回测并解释；任务通过率不低于 90%，该拒绝的全部拒绝 |
| A1.6 | 研究看板：费用、步数、工具报错、候选数 | Claude | 看板有数据；预算到顶时模型调用停下 |
| A1.7 | 魔改 M1：调模型之前也能休眠（架构文档 §8.1） | Claude | pi-durable 自带的测试全过；新增测试证明超预算后一次模型请求都不发；写一页讲解，说清任务、阶段、检查点、信号怎么配合 |

### P1 LLM 闭环（可以和 P2 交替进行）

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 1.1 | 研究机升配；数据湖同步 | Claude 配置（你升配） | 循环断开后能续跑 |
| 1.2 | evaluator：复用 A1.2 的编译，加上 walk-forward 回测、打分、报错原文反馈 | Claude | 故意出错的候选都记 0 分，并带回报错原文 |
| 1.3 | OpenEvolve 配置，在种子策略里标出 EVOLVE-BLOCK | Claude | 循环能跑起来 |
| 1.4 | 晋级门 1–4 | Claude | 按规则批量出结果 |
| 1.5 | 看板加上候选数、失败分布、各门通过率；OpenEvolve 的费用记进同一本账；入选策略的说明文档 | Claude | 看板有数据；预算到顶自动暂停并发通知；每个过了门 4 的候选都有一页说明 |
| 1.6 | 无人值守验收 | 一起 | 连续 72 小时，候选持续入库，单个候选出错不中断循环 |

P1 和 P2 互不依赖，Claude 可以交替推进；你这段时间的重点是吃透 P0 的模块，并开始读 P1 的讲解。

### P2 模拟盘链路

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 2.1 | `spsc_ring` 和变长记录的字节环 | Claude | 单测 + TSan 下的多线程压力测试 |
| 2.2 | `venues/binance` 行情部分：WS、保活、23 小时换连接、REST 补数 | Claude | 断线重连后 K 线序列没有洞、没有重复 |
| 2.3 | `libs/md`：归一化、去重、陈旧检测 | Claude | 单测；Claude 写的 fuzz 目标跑满约定时长不崩 |
| 2.4 | `apps/trader`：线程装配、core 循环、等待策略、输入日志、paper 撮合 | Claude | 本机连真实行情跑通，paper 子账户能成交 |
| 2.5 | recorder（归一化行情和原始帧两份记录文件，Python 转 Parquet）、admin（/metrics、/state、/cmd、Postgres、watchdog） | Claude | 看板上能看到数据 |
| 2.6 | 分段延迟打点和直方图；`apps/mdbench` | Claude | 直方图上看板；mdbench 有基线记录 |
| 2.7 | 部署到交易机：systemd、Prometheus、Grafana、qctl.sh | Claude（机器由你开） | 交易机 7×24 运行 |
| 2.8 | 对齐测试三项；拔网线、杀进程、交易所断连三类演练 | 一起 | 架构文档 §13 P2 那一行的完成标准 |

### P3 小资金实盘

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 3.1 | `venues/binance` 下单部分：REST 签名、限频令牌桶、用户数据流、订单状态映射 | Claude | 在合约测试网上完成下单、撤单、部分成交、查单 |
| 3.2 | 死人开关 | Claude | 测试网上杀掉 trader 后，挂单按时被交易所撤掉 |
| 3.3 | risk-guard | Claude | 测试网上越线后绕过 trader 撤单平仓 |
| 3.4 | 晋级门 5–6；批准签名和验签 | Claude | 模拟盘对比报告自动生成；没有签名、签名和 .wasm 对不上、重用旧签名，三种情况交易机都拒绝加载到实盘子账户 |
| 3.5 | 衰减监控与自动降级（架构文档 §8.5） | Claude | 人为把一个策略的实盘收益改差后，能自动降到 PAPER 并告警 |
| 3.6 | 风控演练 | 一起 | 每条风控规则都有演练记录 |
| 3.7 | 小资金上线 | 你操作（Key 和资金） | 对账连续 7 天零差异 |

### 练习项 X1–X6

P2 做完之后穿插着做，不挡主线。Claude 出实验方案（测什么、怎么控变量）、写代码、跑数字；每项留一页 `docs/perf` 记录，写明结论和背后的原理（缓存行、内存序、分支预测等）。你要能讲清每个数字为什么是这样。

### P4 扩展

按需求来，见架构文档 §13。

## 6. CI 检查

每次推送都跑：

- Python：ruff、pytest。harness：类型检查。两者合起来用本地假模型做回放测试，不在 CI 里真实调用模型。
- Release 构建 + 单测，警告当错误（`-Wall -Wextra -Werror`）。
- ASan + UBSan 构建跑单测；TSan 构建跑多线程测试。
- clang-format 检查；cbindgen 重新生成 `abi.h`，和仓库里的比对。
- 用种子策略跑回测，结果的哈希和仓库里的基准文件比对。Mac 提交前在本地也跑一次，两边都对得上，就证明跨平台一致。

## 7. 记录（作品集和面试素材）

| 目录 | 写什么 |
|---|---|
| `docs/perf/` | 每项性能实测一页：日期、机器、构建哈希、方法、改动前后的数字、火焰图 |
| `docs/evals/` | 每次评测一页：日期、模型、提示词版本、各项数字、和上一版的对比、典型错例 |
| `docs/incidents/` | 每次线上事故一页：现象、怎么发现的、定位过程、根因、修复、之后补的告警或测试 |
| `docs/notes/` | 每个模块一页讲解（§1），加上你提的问题和答案；读书笔记也放这里 |
| `docs/notes/resume.md` | 每个阶段打 tag 时补一段项目描述和关键数字，直接给简历用。如实写「基于 pi-durable」，把重点放在自己做的内核改动、预算审批、工具、评测和数字上 |

作品集可以公开 `agent/`、`libs/`、`apps/`、`bench/`、`fuzz/` 和 `docs/` 里的评测与性能记录；`strategies/`、`research/strategy/` 里的策略和 registry 不放出去。公开前先扫一遍 git 历史里有没有密钥。

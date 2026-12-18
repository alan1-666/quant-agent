# web3-quant 开发流程

> 配合 `docs/ARCHITECTURE.md`（v0.4）。2026-12-01 草稿。
>
> 两个目标同时要满足：系统能跑起来赚钱；你本人练出 C++ 低延迟岗位要的能力，并留下能拿出手的代码、数字和线上经历。流程按这两个目标来定。

## 1. 分工

原则：面试会细问的 C++ 部分由你亲手写；其余的由 Claude 写，好让系统尽早跑起来。

| 谁 | 写什么 |
|---|---|
| 你 | `libs/core`（定点数、消息结构体、spsc_ring、延迟直方图、记录文件和列文件的读写）；`libs/oms`；`libs/risk`；`libs/md`（含 L2 盘口）；`libs/venues/binance`（WS、REST、签名、限频、用户流、死人开关）；`apps/trader` 的线程装配和 core 循环；`apps/backtest` 的事件循环和数据布局；`apps/mdbench`；分段延迟打点；练习项 X1–X6 |
| Claude | 工程骨架（CMake、vcpkg、cargo workspace、CI、格式和静态检查）；Rust 的 `sdk`、`strategies/template`、种子策略；`libs/wasm`；`libs/sim`；`research/` 下全部 Python（数据下载、评估器、晋级流水线、registry）；recorder、admin 线程；risk-guard；fuzz 目标；`deploy/`（systemd、Prometheus、Grafana、qctl.sh）；Hyperliquid 接入（P4） |
| Claude 对你的代码 | 写测试用例清单；按面试官的视角审代码；每个模块审完提 3–5 个面试式追问，你的回答记进 `docs/notes/` |

## 2. 环境

- **开发机（Mac）**：Homebrew 的 LLVM（固定一个大版本；Apple 自带的 clang 不带 libFuzzer）、CMake + Ninja、vcpkg（manifest 模式，开二进制缓存）、rustup（加 `wasm32-unknown-unknown` 目标）、Python 用 uv 管理。
- **CI**：GitHub 私有仓库，用 Actions 的 Linux x86-64 runner。
- **研究机**：P1 开始需要，AWS 东京的 Linux x86-64 云主机（Spot），和交易机同一个 VPC。跑 OpenEvolve 循环、registry、数据湖；回测吞吐和微基准也在这台测。只放 LLM 的 API Key。
- **交易机**：P2 开始需要，AWS 东京的 Linux x86-64，长期开着。链路延迟数字在这台上测。
- **交易所**：子账户和 API Key 由你自己建。Key 只放交易机上权限 600 的文件里，不进仓库、不进对话。下单先在币安合约测试网跑通，再上小资金。

## 3. 仓库和提交

- 现在还不是 git 仓库，P0 第一步 `git init`。
- main 一条主干，不开长期分支。一个模块拆成一串小提交，每次提交前本地单测要过。
- 推送到 GitHub 由你决定。
- 每个阶段验收通过后打 tag：`p0`、`p1`……

## 4. 每个模块的开发循环

1. **头文件先行**：接口和不变式写成注释，谁写实现谁写头文件。
2. **测试先行**：GoogleTest，覆盖正常路径、边界、故障（断线、乱序、重复、超时）。用户写的模块，Claude 先给一份用例清单。
3. **实现**。
4. **本地检查**：单测 → ASan + UBSan；多线程模块再跑 TSan；解析器加 fuzz。
5. **审查**：Claude 审，看正确性、未定义行为、对象生命周期、内存序、缓存行、内存分配；提追问，答案记进 `docs/notes/<模块>.md`。
6. **性能**：有性能目标的模块跑 Google Benchmark，基线记进 `docs/perf/`。
7. **提交**：本地提交；Mellos 图上对应的节点改成 done，并写上证据（例如「单测 23 条通过，TSan 干净」）。

## 5. 各阶段顺序

### P0 数据 + 回测

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 0.1 | `git init`；CMake + vcpkg、cargo workspace、CI 骨架、clang-format | Claude | 空工程在 Mac 和 CI 上都能构建，跑通一个空测试 |
| 0.2 | `libs/core`：定点数、refdata、消息结构体、时钟接口、列文件 mmap 读写 | 你 | 单测覆盖定点数运算和取整的边界；列文件写出再读回逐字节一致 |
| 0.3 | `sdk` + `strategies/template` + 种子策略 | Claude | `cargo test` 通过；编出的 .wasm 导入表为空 |
| 0.4 | `libs/wasm`：加载检查、fuel、内存上限、读 panic 信息 | Claude | 故意写越界、死循环、带导入的模块，各自按预期被拒绝或 trap |
| 0.5 | `libs/sim` | Claude | 单测覆盖架构文档 §7.2 的每条规则 |
| 0.6 | `libs/risk`（事前部分）、`libs/oms` | 你 | 单测覆盖 §5.1、§6.1 第 1 层的每条规则和订单状态机的每条边 |
| 0.7 | Python 数据下载：币安永续 1m K 线、资金费率 → Parquet，再转成 backtest 用的列文件 | Claude | 和 REST 抽查一致，没有洞、没有重复；Parquet 和列文件逐行对得上 |
| 0.8 | `apps/backtest` | 你 | 跑通种子策略，输出 result.json 和权益曲线 |
| 0.9 | 确定性验收 | 一起 | 两次运行逐字节一致；Mac 和 Linux 逐字节一致；手算的小样例对得上 |
| 0.10 | 回测吞吐基线 | 你 | 第一页 `docs/perf` 记录：每秒处理的 K 线条数、火焰图 |

### P1 LLM 闭环（Claude 主导，和 P2 同时进行）

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 1.0 | 开研究机：VPC、安全组（只放行交易机 → 研究机）、Postgres、数据湖同步、LLM API Key 存 600 文件 | Claude 配置（机器和 Key 由你开） | Mac 能 SSH 上去跑回测；循环断开后能续跑 |
| 1.1 | registry 表结构 | Claude | 能存代码、.wasm、sha256、指标、阶段 |
| 1.2 | evaluator：cargo 编译、加载检查、walk-forward 回测、打分、报错原文反馈 | Claude | 故意出错的候选都记 0 分，并带回报错原文 |
| 1.3 | OpenEvolve 配置，在种子策略里标出 EVOLVE-BLOCK | Claude | 循环能跑起来 |
| 1.4 | 晋级门 1–4 | Claude | 按规则批量出结果 |
| 1.5 | 无人值守验收 | 一起 | 连续 72 小时，候选持续入库，单个候选出错不中断循环 |

P1 不碰你负责的 C++，所以这段时间你可以直接开始 P2。

### P2 模拟盘链路

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 2.1 | `spsc_ring` 和变长记录的字节环 | 你 | 单测 + TSan 下的多线程压力测试 |
| 2.2 | `venues/binance` 行情部分：WS、保活、23 小时换连接、REST 补数 | 你 | 断线重连后 K 线序列没有洞、没有重复 |
| 2.3 | `libs/md`：归一化、去重、陈旧检测 | 你 | 单测；Claude 写的 fuzz 目标跑满约定时长不崩 |
| 2.4 | `apps/trader`：线程装配、core 循环、等待策略、输入日志、paper 撮合 | 你 | 本机连真实行情跑通，paper 子账户能成交 |
| 2.5 | recorder（归一化行情和原始帧两份记录文件，Python 转 Parquet）、admin（/metrics、/state、/cmd、Postgres、watchdog） | Claude | 看板上能看到数据 |
| 2.6 | 分段延迟打点和直方图；`apps/mdbench` | 你 | 直方图上看板；mdbench 有基线记录 |
| 2.7 | 部署到交易机：systemd、Prometheus、Grafana、qctl.sh | Claude（机器由你开） | 交易机 7×24 运行 |
| 2.8 | 对齐测试三项；拔网线、杀进程、交易所断连三类演练 | 一起 | 架构文档 §13 P2 那一行的完成标准 |

### P3 小资金实盘

| # | 步骤 | 谁 | 完成标准 |
|---|---|---|---|
| 3.1 | `venues/binance` 下单部分：REST 签名、限频令牌桶、用户数据流、订单状态映射 | 你 | 在合约测试网上完成下单、撤单、部分成交、查单 |
| 3.2 | 死人开关 | 你 | 测试网上杀掉 trader 后，挂单按时被交易所撤掉 |
| 3.3 | risk-guard | Claude | 测试网上越线后绕过 trader 撤单平仓 |
| 3.4 | 晋级门 5–6 | Claude | 模拟盘对比报告自动生成 |
| 3.5 | 风控演练 | 一起 | 每条风控规则都有演练记录 |
| 3.6 | 小资金上线 | 你操作（Key 和资金） | 对账连续 7 天零差异 |

### 练习项 X1–X6

P2 做完之后穿插着做，不挡主线。每项由你做，Claude 先出实验方案（测什么、怎么控变量），做完审数字。每项留一页 `docs/perf` 记录。

### P4 扩展

按需求来，见架构文档 §13。

## 6. CI 检查

每次推送都跑：

- Release 构建 + 单测，警告当错误（`-Wall -Wextra -Werror`）。
- ASan + UBSan 构建跑单测；TSan 构建跑多线程测试。
- clang-format 检查；cbindgen 重新生成 `abi.h`，和仓库里的比对。
- 用种子策略跑回测，结果的哈希和仓库里的基准文件比对。Mac 提交前在本地也跑一次，两边都对得上，就证明跨平台一致。

## 7. 记录（作品集和面试素材）

| 目录 | 写什么 |
|---|---|
| `docs/perf/` | 每项性能实测一页：日期、机器、构建哈希、方法、改动前后的数字、火焰图 |
| `docs/incidents/` | 每次线上事故一页：现象、怎么发现的、定位过程、根因、修复、之后补的告警或测试 |
| `docs/notes/` | 每个模块审查时的追问和你的回答 |

以后要做作品集，可以把 `libs/`、`apps/`、`bench/`、`fuzz/` 拆出来单独开源；`strategies/`、`research/` 里的策略和 registry 不放出去。

# 研究机记录

> 不写 IP、密码和密钥。登录用本机 `~/.ssh/config` 里的别名，只用密钥。

## 机器

- 2 核、内存 7 GB、硬盘 96 GB，Ubuntu 24.04。
- 这台机器还有别的用途，所以**只放不执行模型生成代码的东西**：行情录制、链上索引、Postgres、看板（看板写好了，还没装）。模型写的策略的编译和运行、OpenEvolve、agent 放到另一台机器上。

## 2026-12-18 初始化

**新装的**

- 系统用户 `quant`：不能登录，家目录 `/opt/quant`，权限 750。
- Postgres 16（系统包）：只监听本机。库 `quant`，角色 `quant`，通过本机套接字按系统用户认证，没有密码。
- Python 3.12 虚拟环境：`/opt/quant/venv`。
- 代码：`/opt/quant/app`，由 `deploy/deploy.sh <别名>` 从本机当前提交打包过去，上一版留在 `/opt/quant/app.old`。

**服务**

| 单元 | 作用 |
|---|---|
| `quant-poly-markets.timer` | 每小时触发一次 `quant-poly-markets.service`，拉全部未关闭盘口 |
| `quant-poly-feed.service` | 订单簿推送、重建、对账、机会计算，常驻，挂了 10 秒后自动拉起 |

两个服务都以 `quant` 身份运行，系统目录只读，看不到 `/home`。门槛是 20,000 美元，写在服务文件的环境变量里。两个都在当天停了，见下面。

## Polymarket 采集的实测

2026-12-18，门槛 20,000 美元，刚部署完的前 6 分钟：

| 项 | 研究机 | 本机（经代理）对比 |
|---|---|---|
| 拉一遍全量盘口 | 103,618 个，4 分 12 秒 | 22 分 45 秒 |
| 订阅 | 6,383 个代币，79 个组合，30 秒内全部同步 | 相同 |
| 断线 | 0 次 | 三分钟约 1 次 |
| 序号跳号 | 0 | 0 |
| 对账 | 5 次共 1,935 个可比，不一致 0 | 零不一致 |
| 每秒增量 | 约 2,700 条 | 约 1,800 条 |
| 资源 | CPU 约占一个核的 23%，内存 147 MB | — |
| 入流量 | 约每秒 1.9 MB，折合一天约 165 GB | — |
| 机会 | 0 | 0 |

- 本机那个「连接被直接掐断」的问题，在研究机上没有出现，基本可以确定是本地代理造成的。观察时间只有 6 分钟，还要看更长时间。
- **流量比预想的大**：一个月约 5 TB。

同一天晚些时候改成「只订组合用到的代币」，门槛降到 1,000 美元：订阅 6,757 个代币、599 个组合；每秒增量约 3,400 条，CPU 约占一个核的 35%，内存 187 MB，入流量约每秒 2.7 MB（一天约 230 GB）。零断线、零跳号，对账零不一致。流量没有降下来，因为多选项的大事件本身就很活跃。

加入梯子之后：订阅 8,100 个代币、6,260 个组合；每秒增量约 5,000 条，CPU 约占一个核的 43%，内存 210 MB。零断线、零跳号，对账零不一致。

## 2026-12-18 停掉 Polymarket 采集

项目收窄到只做币安永续。`quant-poly-feed.service` 和 `quant-poly-markets.timer` 已停止并取消开机自启，入流量从每秒 2.7 MB 降到约 31 KB。数据库里的数据（约 835 MB）留着。

2026-12-24 这几个单元从仓库里删掉了。以前部署时拷进机器的那几份不会自己消失，下次部署以后手工删一次：

```bash
ssh <别名> 'systemctl disable --now quant-poly-feed.service quant-poly-markets.timer; rm -f /etc/systemd/system/quant-poly-*; systemctl daemon-reload'
```

## 2026-12-20 开始录 Hyperliquid 行情

| 单元 | 作用 |
|---|---|
| `quant-hl-record.timer` | 每 12 小时（UTC 00:20、12:20）触发一次 `quant-hl-record.service` |
| `quant-hl-record.service` | 录全部未下架永续的 1 分钟线和资金费到 `/opt/quant/data`，录完自检；有洞、有品种失败时退出码 3 |

只读公开接口，不执行模型生成的代码，以 `quant` 身份运行，只能写 `/opt/quant/data`。

```bash
ssh <别名> 'systemctl status quant-hl-record --no-pager | head -5; journalctl -u quant-hl-record -n 20 -o cat'
```

## 2026-12-22 开始索引 Uniswap 池子

| 单元 | 作用 |
|---|---|
| `quant-chain-index.timer` | 每 12 小时（UTC 06:20、18:20）触发一次 `quant-chain-index.service` |
| `quant-chain-index.service` | 依次做三件事：把 WETH/USDC 0.05% 池的事件追到链头附近、取每分钟的 gas 价、转成 1 分钟 K 线；第一次从 2024-12-01 拉起，要几天（公共网关每天限流量）；失败 10 分钟后自动重试，节点要密钥的除外 |

同样只读公开接口，以 `quant` 身份运行，只能写 `/opt/quant/data`。

12-24 起公共网关不带密钥就不让用，事件停在已经拉到的 2,729 段。机器上那份旧单元每 10 分钟重试一次，失败了 143 次，**12-25 把定时器关了**，数据留着。

要接着拉：先弄一个带密钥的地址，写成节点文件（见 `chain-indexer.md`）；再给仓库里 `deploy/quant-chain-index.service` 的第一条命令加上 `--node-file`，部署（直接改机器上的没用，下次部署会盖掉）；最后打开定时器，部署脚本不会替你开：

```bash
ssh <别名> 'systemctl enable --now quant-chain-index.timer'
```

## 2026-12-25 加录 Hyperliquid 股票区

| 单元 | 作用 |
|---|---|
| `quant-hl-record-xyz.timer` | 每 12 小时（UTC 02:20、14:20）触发一次 `quant-hl-record-xyz.service` |
| `quant-hl-record-xyz.service` | 录股票区全部在交易的合约，存到 `/opt/quant/data/lake/hyperliquid_xyz/`，录完自检，退出码的意思和原来那份一样 |

第一轮：143 个品种，新增 698,774 根，用了 39 分钟，占 11 MB，没有失败、没有洞。

这次部署也是第一次用上收紧过的部署脚本：`/opt/quant` 改归 root，单元文件从只有 root 能写的 `/opt/quant-build` 里拿。原来那份录制用新代码离线检查过，没有洞；又在这台机器上连真接口试录了 BTC 和 ETH，正常。

## 2026-12-26 加录两家股票合约的盘口

| 单元 | 作用 |
|---|---|
| `quant-book-record.timer` | 每 10 分钟整触发一次 `quant-book-record.service`。漏了不补跑 |
| `quant-book-record.service` | 存币安和 Hyperliquid 股票区全部合约的盘口，到 `/opt/quant/data/lake/books/`。有一家或有品种没取到，退出码 3 |

头三轮（03:10 到 03:30 UTC）每轮 147 加 273 个，一个不少。原来两份录制用这一版代码检查过，都没有洞。

同样只读公开接口，以 `quant` 身份运行，只能写 `/opt/quant/data`。讲解见 `book-record.md`。

## 2026-12-26 存交易时段，下载股票合约的历史

- **盘口录制换成新版**，每天多存一份各市场的交易时段，到 `/opt/quant/data/lake/schedule/`。部署后第一轮（06:10 UTC）盘口 147 加 273 个，一个不少，七个市场的时段都存下了。
- **12 只币安股票合约的历史**在 `/opt/quant/data` 的 `raw/`、`lake/binance_um/`、`col/binance_um/` 下，一共 306 MB。手动跑的，没有定时任务，1 月初要再跑一次补 12 月。

放在这台机器上下，是因为品种信息和结算价格要走币安接口，本机被按地区拒绝。这台只下载和转换，不跑回测。

# 研究机运维：看板、告警、编译隔离、部署

代码在 `deploy/research/`、`research/ops/`、`research/ledger/views.sql`，测试在 `tests/ops/`。

**状态（2026-12-23）**：代码和本机能做的验证做完了，还没有在任何一台真机上装过。要在真机上核对的见文末检查单。

## 它解决什么问题

agent 和进化循环要自己跑几天没人看着。四件事不能靠运气：

1. 花了多少钱、有没有产出，随时看得到。
2. 该跑的停了，会有人知道。
3. 模型写的代码在编译时偷不走密钥和锁箱数据。
4. 数据库坏了能恢复。

## 两台机器各放什么

| | 采集那台（现有的，记作 A） | 跑 agent 那台（第二台，记作 B） |
|---|---|---|
| 放什么 | Postgres、行情录制、链上索引、Grafana、备份 | agent、编译、回测、进化循环、策略衰减检查 |
| 有什么密钥 | Telegram 令牌、看板密码 | 模型的 Key、数据库密码 |
| 能不能随时关 | 不能，录制断了补不回来 | 能，再开起来接着跑 |

B 连 A 的数据库走 SSH 隧道，A 的 Postgres 不对外开端口。两台都没有交易所 Key。

## 按什么顺序做

标了【你】的要你自己做，其余的我来。路径里的 A、B 换成你 `~/.ssh/config` 里的别名。

### 第一步：A 上开看板和告警（不用等第二台机器）

1. 我：装 Grafana 的官方系统包（apt 源 `apt.grafana.com`，包名 `grafana`）。
2. 【你】在 Telegram 里找 BotFather 建一个机器人，拿到令牌；给机器人发一句话，再查出对话编号。
3. 【你】在 A 上建目录 `/etc/quant`（权限 755）和文件 `/etc/quant/grafana.env`，照 `deploy/research/grafana.env.example` 填三行：看板密码、令牌、对话编号。属主 root，权限 600。
4. 我：`deploy/deploy.sh A collect dashboard`。
5. 【你】`ssh -L 3000:127.0.0.1:3000 A`，浏览器开 `http://127.0.0.1:3000`，用 admin 和刚才的密码登录。在「告警 → 联系点」里点测试，手机上要收到一条。

### 第二步：准备 B

1. 【你】开一台 x86-64 的 Ubuntu 24.04，建议 8 核 16 GB、100 GB 硬盘。把 SSH 别名加进本机配置。
2. 我：装软件、建用户和目录。

```bash
apt install -y build-essential clang cmake ninja-build rustup python3-venv rsync   # 另外装 Node 24
adduser --system --group --home /opt/quant --shell /usr/sbin/nologin quant
chown root:quant /opt/quant && chmod 750 /opt/quant   # 这一层归 root，原因见取舍第 9 条
install -d -o quant -g quant /opt/quant/venv /opt/quant/data
sudo -u quant python3 -m venv /opt/quant/venv
install -d -m 755 /etc/quant
```

3. 我：在 A 的数据库里建 `research` 账号。它登录后自动变成 `quant`，这样两边建的表是同一个主人；少了后两句，程序启动时补建表会报「不是属主」（本机试过）。

```sql
create role research login;
grant quant to research;
alter role research set role quant;
\password research
```

4. 我：打通隧道。B 上生成一把没有口令的 SSH 密钥 `/etc/quant/db_tunnel_key`（属主 quant，权限 600）；A 上建一个不能登录的用户 `quant-tunnel`，它的 `authorized_keys` 只放一行，这把钥匙就只能转发到数据库端口：

```
restrict,port-forwarding,permitopen="127.0.0.1:5432" ssh-ed25519 …
```

   再照 `db_tunnel.conf.example` 写 `/etc/quant/db_tunnel.conf`，把核对过指纹的主机公钥写进 `/etc/quant/db_tunnel_known_hosts`。

5. 我：把行情同步到 B 的 `/opt/quant/data`，要 `col/` 和 `refdata.json`。rsync 带上 `--rsync-path="sudo -u quant rsync"`，不以 root 往 quant 的目录里写。里面有锁箱数据，靠下面的隔离挡住编译。

### 第三步：放模型的 Key

1. 【你】在 B 上建 `/etc/quant/research.env`，照 `research.env.example` 填：数据库密码、模型接口地址、模型的 Key。属主 root，权限 600。
2. 【你】告诉我用哪个模型，我照 `model.json.example` 写 `/etc/quant/model.json`。里面没有密钥，但单价必须填对：预算是按它算的。

### 第四步：装 agent

我：`deploy/deploy.sh B agent`。它会编回测程序、装编译隔离，然后自动跑隔离自检。**有一项没过就停下，后面的服务一个都不启动。** 以前装过的、会编译策略的服务（进化循环、叫醒、衰减检查）也停掉并取消开机自启，quant 的 sudo 权限收回，手工跑 agent 也编不了。修好后重新部署就恢复；原来开着进化循环的，部件要写 `evolve`。

试一次：

```bash
ssh -t B 'quant-agent run --skill strategy-research --cap 1 "写一个资金费率策略并回测"'
```

下一个整点 40 分之后，看板的「每次运行」里会出现这一次。

### 第五步：开进化循环

1. 【你】定每天最多花多少钱（现在是 10 美元）：`update llm_budget set daily_usd = 10;`
2. 我：`deploy/deploy.sh B evolve`。这一项会一直花钱，所以不跟着 agent 自动装。

以后部署 B 都要写上 `agent` 或 `evolve`，漏写会被拒绝。

## 常用命令

| 想做什么 | 命令 |
|---|---|
| 停掉进化循环，不要告警 | `systemctl disable --now quant-evolve` |
| 再打开 | `systemctl enable --now quant-evolve` |
| 看哪里有问题 | 看板的「自检」表，或 `journalctl -u quant-<服务名> -n 50` |
| 重跑隔离自检 | `python3 /opt/quant-build/src/deploy/research/sandbox_check.py` |
| 恢复备份 | `pg_restore --no-owner -d <空库> /opt/quant/backup/<文件>` |

## 编译隔离怎么拦的

策略是模型写的。运行时有 wasm 沙箱，编译时没有：一句 `include_str!("/etc/quant/research.env")` 就能把 Key 编进模块，再从报错或回测里传出去。第一道防线是编译前扫源码（见 `registry.md`），它只是为了早报错。真正的边界是这一道：

```
quant（跑 agent 的用户）
  │ 源码从标准输入进，没有命令行参数
  ▼
sudo -n /usr/local/sbin/quant-build      sudoers 只放行这一条，带任何参数都不许
  │ 固定的一组限制
  ▼
systemd-run：用户 quant-build，没有网络，看不见 /etc/quant、/opt/quant 和 /dev/shm
  │ 在一块用完就扔的内存盘里跑 cargo，内存 2 GB，最长 330 秒
  ▼
一行 JSON 从标准输出出 → 回到 quant 这边检查模块
```

开关是环境变量 `QUANT_BUILD_SANDBOX`。不设就和原来一样在本进程里编，开发机上就是这样用。

## 告警

| 告警 | 什么时候响 |
|---|---|
| 当日费用到 80%、到 100% | 共用账本里今天（UTC）的花费除以上限。没设上限也算到顶 |
| 录制或索引断档 | 录制超过 26 小时没跑、上一轮有洞；链上索引超过 26 小时没有新的事件文件、中间缺段，或者 1 分钟 K 线超过 26 小时没重写 |
| 进化循环停了 | 服务该开却没在跑；或者在跑但两小时没调过模型。预算用完的等待不算 |
| 有服务失败 | 自检时有 `quant-*` 单元处于失败状态，或者失败后在等自动重启。包括备份和会话导出 |

后三条看的是自检写进 `ops_check` 表的结果。自检每 15 分钟一次；超过 1 小时没更新，说明自检或者整台机器没了，同样告警。没修好半天再提醒一次。

## 设计取舍

1. **看板只读视图，不直接读表。** 口径写在一个 SQL 文件里，能在本机用样例数据测。Grafana 的数据库角色只有这些视图的权限，看不到源码，也改不了数据。
2. **锁箱结果在看板上，但不给模型。** 视图里能看到候选停在锁箱这一步。MCP 服务和进化循环不许读 `ops_` 开头的视图，有一条测试扫代码守着。
3. **自检写数据库，Grafana 发通知。** 没有自己写发 Telegram 的代码。好处是「自检自己死了」也能发现：看时间旧不旧就行。自己发通知的脚本死了就是一片安静。
4. **隔离用 systemd，不用 Docker。** 机器上本来就有；限制写在一个文件里，一眼看得完；不用多养一个有 root 权限的守护进程。
5. **包装脚本加 sudo，而不是放行 systemd-run。** 放行 systemd-run 等于给 root：参数里写 `User=root` 就行。包装脚本不收参数，限制都写死。
6. **没用 socket 激活。** 让 systemd 监听一个本机套接字，连上就拉起编译单元，可以连 sudo 都不要。选 sudo 是因为命令行能用假的 systemd-run 在本机核对。代价是会编译策略的那几个服务不能开 `NoNewPrivileges`。
7. **模块检查放在隔离区外面做。** 里面那个进程万一被攻破，也不能替自己说「合格」。
8. **两边对版本。** 隔离区用的是另一份代码（属主 root）。结果里带着代码指纹，和外面对不上就报错，不会悄悄用旧的工具包编。
9. **root 不碰 quant 能改的东西。** 部署是以 root 跑的，quant 是跑模型的用户，要当成可能被攻破。两条规矩：
   - 装进系统的单元和脚本只从 `/opt/quant-build/src` 拿。原来从 `/opt/quant/app` 拷，那个目录 quant 能改：它改一下单元文件，下次部署就成了 root。
   - `/opt/quant` 这一层归 root，quant 只拥有里面的几个目录。否则它把 `runs` 换成指向 `/etc/cron.d` 的软链接，root 下次执行「建目录、把属主改成 quant」，就把那个系统目录送给它了。部署第一步先收回属主，再查有没有事先放好的软链接，有就停。顺序不能反：先查后收，中间还能换。
10. **会话导出抢同一把锁。** pi-durable 要求同一个会话文件同时只有一个进程写，而且自己不加锁。导出、叫醒、手工运行都先拿 `agent.lock`，定时的拿不到就等下一轮。代价是同时只能跑一个 agent。

## 踩过的坑

- `RestrictAddressFamilies=none` 写在单元文件里是对的，传给 systemd-run 会报错，得留空。翻 systemd 255 的源码才发现。
- 新的网络空间里不一定只有 `lo`，有些内核会自动放几块没启用的隧道网卡。自检改成看路由。
- `PrivateDevices=yes` 会把宿主机的 `/dev/shm` 原样带进来，`ProtectSystem=strict` 又不管 `/dev`。只看这两个名字会以为都挡住了，其实编译进程能在那里给下一次编译留文件。现在单独挡掉，自检里也加了这一项。
- 服务失败后等自动重启的那段时间，systemd 不算它 failed。链上索引失败后每 10 分钟重试，永远不会出现在 `systemctl --failed` 里，所以自检按子状态 `auto-restart` 一起查。
- 重跑晋级门时，停在第一道没过的门，后面几道上次的行还留在表里。看板一度把这些作废的结果算成通过。现在前面有一道没过，后面的行就不算。
- 外壳那个 crate 编不过，原来被当成「编译环境坏了」抛异常。外壳是固定的，它编不过只能是策略没导出 `Entry`，现在算源码的问题。

## 已知限制

- **真机上一次都没跑过。** 隔离是不是真的拦得住，以自检脚本在 B 上的输出为准。
- **三个服务依赖别的模块**：`agent wake`、`research.evolve`、`research.live.decay` 由别的分支提供，这里只按约定的命令写了单元。它们没合进来之前装上去会失败、会告警。
- **备份只在 A 本机。** 硬盘坏了一起没。要不要再传一份到别处，等你定。
- **候选「停在哪里」只认晋级门和回测任务里的记录。** 没跑过门的显示「还没过门」。进化循环自己的打分表并进来之后，要把它也接上。
- **每个过门候选的平均成本是摊出来的**：全部费用除以过门的个数，不是逐个追踪。记账之前的老候选不算在内。
- **「有服务失败」是每 15 分钟看一眼。** 反复重启、每次又要跑很久才失败的服务，看的时候可能正在跑，会漏。所以录制、索引、进化循环另外按产出查：文件有没有更新、有没有调过模型。
- **`/opt/quant` 下面不许放软链接。** 数据要放到别的硬盘，用 bind 挂载。
- **两个隔离编译同时跑时用的是同一个系统用户**，进程之间没有再隔开。各自的 `/tmp` 是分开的。
- **录制的缺口补不回来，补不了的洞会一直告警。** 确认过的在 Grafana 里静音，静音期间新的洞也不会响。
- **进化循环在零点后的两小时内卡住，要晚一点才发现。** 前一天可能停在预算上，要给它时间恢复。
- 隔离编译没有限制同时跑几个，每个最多 2 GB。并行数由调用的一方控制。

## 怎么验证的

| 验证了什么 | 怎么做的 | 结果 |
|---|---|---|
| 看板和告警的 SQL | 从 JSON 里取出来，在有样例数据的临时 schema 里执行，和手算的数对；连接的时区故意设成东八区 | 10 块看板、5 条告警全部覆盖 |
| Grafana 角色 | 真的切到那个角色去读 | 视图能读；源码表、门的结果表、改数据都被拒 |
| 告警的触发条件 | 按规则文件里的阈值表达式算，不是测试里自己写死 | 把「大于」改成「小于」，测试会红 |
| 自检 | 造断档、缺段、坏文件、K 线停更、服务反复重启、循环卡住、停在预算上、人为关掉 | 9 条测试 |
| 隔离的命令行 | 假的 sudo 和 systemd-run，后面的 Python 和 cargo 是真的 | 每项限制都在；带参数被拒；种子策略编得出来 |
| 自检脚本自己会不会说瞎话 | 在没有隔离的容器里跑 | 「没拦住」「文件不存在」都没有算成通过 |
| 只读的工具链能不能编 | 把 cargo 和 rustup 目录去掉写权限，家目录设成不存在的 | 能编 |
| 部署和安装脚本 | 假的 ssh 在一个临时目录里真的执行那些命令，外部程序换成假的 | 不写部件时行为不变；自检没过时，会编译的服务都停用；各单元能写到程序要写的目录 |
| quant 能不能借部署变成 root | 测试里模拟 quant 改单元文件、事先放软链接；另外在断网的 Debian 容器里用真的 root 和 quant 跑，部署期间 quant 一直抢着换名字 | 改过的单元没有装进去；有软链接就停，`/etc/cron.d` 的属主没变 |
| 安装前的检查 | 断网的 Debian 容器里走一遍 | 缺密钥、权限不对、没填都会停 |
| 备份 | 假的 pg_dump 测轮换；真的 pg_dump 17 备份再读出来 | 新的没写好时旧的一份不删 |

`tests/ops` 共 68 条。没有 Grafana 和 systemd，所以配置文件只对过官方文档和源码，没有真的加载过。

## 上机检查单

**A（看板）**

- [ ] Grafana 日志里没有 provisioning 报错；`ss -ltn` 里 3000 只在 127.0.0.1
- [ ] 数据源测试通过（走 `/run/postgresql`，用户 grafana，没有密码）
- [ ] 10 块看板都能打开，没有红色感叹号
- [ ] 联系点测试，手机收到
- [ ] 把 `llm_budget` 临时调到低于今天的花费，两条预算告警都收到；改回去，收到恢复通知
- [ ] `systemctl start quant-check@data`，`ops_check` 里三行都是新的
- [ ] `ls -ld /opt/quant` 是 root:quant 750，录制、索引、备份都还能跑
- [ ] `systemctl start quant-backup`，生成一份；恢复到一个空库，数一下 candidate 的行数对得上
- [ ] `systemd-analyze verify /etc/systemd/system/quant-*`，没有「不认识的字段」

**B（agent）**

- [ ] 隔离自检全部通过，把输出贴进这份文档
- [ ] 把 `/usr/local/sbin/quant-build` 里的 `PrivateNetwork` 临时删掉、`InaccessiblePaths` 里的 `/dev/shm` 临时去掉，各跑一次自检，要变成没过，再改回去（证明自检真的在查）
- [ ] 进化循环评过一个候选，`/opt/quant/target/evolve/` 下有它的目录
- [ ] 一次隔离编译要多久；种子策略用它编出来的模块，回测结果和本机的 `result.json` 一致
- [ ] 编译时吃光内存，得到「编不过」，而不是整个循环停下
- [ ] `quant-agent run` 跑通一次，费用进了账本，导出之后看板上有
- [ ] 跑 agent 时另一个 `quant-agent` 会等锁
- [ ] 隧道断开重连：`systemctl restart quant-db-tunnel`，服务能接着用
- [ ] 停掉 `quant-evolve`（不 disable），约一小时内收到告警；disable 之后告警解除
- [ ] 重启机器，该起来的都起来了

## 面试追问

1. **为什么 `forbid(unsafe_code)` 不够？** 它管运行时。`include_str!` 是完全安全的 Rust，但它在编译时读文件。所以要么不让编译器看到文件，要么别把文件放在它读得到的地方。我们两样都做，后一样才是边界。
2. **你怎么证明隔离有效？** 不看配置，去试。自检用和编译完全相同的一组限制跑，真的去打开密钥文件、建套接字、写系统目录，每一项都要被拒绝。「文件不存在」不算，因为那什么都证明不了；所以外层先核对文件确实存在。还有一条故意绕过源码扫描，让编译器自己去读密钥。
3. **给 agent 的用户开了 sudo，不是更危险了吗？** 只有一条命令，不收参数，脚本归 root。它能做的只是「在牢笼里编译一段源码」。更干净的做法是 socket 激活，连 sudo 都不要，我们没选的原因见取舍第 6 条。
4. **部署脚本以 root 跑，有什么风险？** root 在别人能改的目录里写东西，等于替别人写。quant 把目录名换成软链接，root 的 `install -d -o quant` 就会改掉链接指向的目录的属主。解法不是在每条命令前检查，检查和使用之间还能换；而是让那一层目录归 root，名字换不了。
5. **告警系统自己挂了怎么办？** 自检挂了，表里的时间变旧，Grafana 会报。Grafana 挂了没人知道，这是现在的缺口。要补就得放在这台机器外面。
6. **预算到 100% 才停，会不会超？** 告警只是通知，真正停下来要靠花钱的那一侧在每次调用前查账本，那是 harness 和进化循环的代码，不在这个模块。看板读的是同一本账，不另算一份。
7. **判断循环停没停，为什么不直接看进程在不在？** 进程在不等于在干活。所以进化循环看的是「多久没调过模型」，链上索引看的是「第一步的文件有没有在增加、最后一步的 K 线有没有重写」。
8. **看板上的数怎么保证是对的？** 每条 SQL 都从看板文件里取出来，在样例数据上执行，和手算的比。看板加一块新图，测试会先红，提醒补上核对。

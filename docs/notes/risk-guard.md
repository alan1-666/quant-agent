# risk-guard：独立的风控守护进程

代码在 `apps/risk_guard`，配置样例 `config/guard.example.json`。

## 它做什么

trader 里已经有两层风控：每张单下单前检查，每个策略、每个账户盯着亏损熔断。但它们都活在 trader 进程里。trader 卡死、逻辑写错、内存坏了，这两层一起没了。

risk_guard 是第三层，另一个进程，另一套 Key。它不链接 trader 和订单管理的代码，不读 trader 的任何文件，只问交易所三件事：权益多少、拿着什么、还有没有挂单。

每个账户每 5 秒查一次。下面任何一条连着两次成立，就触发：

| 条件 | 配置 |
|---|---|
| 当日亏损到了比例 | `day_loss`，默认 5% |
| 全部持仓的市值超过上限 | `max_exposure`，必填 |
| 持有白名单之外的品种 | `symbols` |

触发之后按顺序：

1. 在内存里锁住，马上存盘。
2. 告诉 trader 停掉这个账户（`POST 127.0.0.1:8088/cmd`）。不等结果；没说成的，锁着的每一轮再说一次。
3. 撤掉全部挂单。
4. 看持仓，按带价格保护的 IOC 只减仓单平掉，隔 1 秒再看。没平完就告警、再试，一轮最多平 5 次，然后回去再撤一遍单、再请 trader 停一次。
5. 空仓以后也不解锁。每一轮照样撤单、看持仓，冒出新的就再清一遍。

只有人工 reset 能解锁，重启不能。reset 要口令，见「关键取舍」。

## 文件

| 文件 | 内容 |
|---|---|
| `venue.hpp` | 一个账户的四个动作：看、撤、平、核对 |
| `binance.cpp`、`hyperliquid.cpp`、`uniswap.cpp` | 三家的适配，都是包一层现成的请求客户端 |
| `guard.cpp` | 判断、锁、清仓的循环、指标和命令 |
| `config.cpp` | 配置和存盘 |

单线程。每个账户一个协程，一个账户在等回答，不挡着别的账户。定时核对另有协程、另有连接，它卡住了，查账户和平仓照常。

## 关键取舍

**连着两次才触发。** 标记价突然跳一下又回来，权益也跟着跳。只看一次会误平。代价是晚 5 秒。中间查询失败的不算数，也不清零；只要有一次查到没越线，就从头数。

**查不到只告警，不平仓。** 交易所短暂不可用很常见，这时手里的持仓数是旧的，照着它平更危险。15 秒没回答算一次失败；从上次查到算起，30 秒、2 分钟、10 分钟各告警一次，之后每 10 分钟一次，第一次之后是「严重告警」。查询间隔配得比 15 秒长，第一次告警就推到「间隔加 15 秒」，不然正常的等待也会报。

**参照点按交易所的日期。** UTC 当天第一次查到的权益是参照点，存盘，重启接着用。判断日期用交易所返回的时间，本机的钟被拨动不影响。日期只往前换，往回跳几秒不会换回昨天。

**参照点也要防坏数据。** 正好在零点读到一个坏的数，当天的亏损就全错了。所以相邻两次读数相差不到触发线的一半才认，认的是前一次。认下来之前沿用昨天的；停了两天以上，旧的不用。

**先存盘再动手，存不了也照样动手。** 顺序反过来，平到一半断电，重启就忘了自己锁过。但是盘坏了不能成为不平仓的理由，所以失败时只告警，之后每秒补写一次。反过来，reset 时存不了盘就不解锁，不然重启后又锁上了，人却不知道。

**存盘文件坏了拒绝启动。** 当成没有，等于把锁解开、把当天的亏损抹掉。

**不知道结果的单，绝不重发。** 三家做法不同：

| 场所 | 做法 |
|---|---|
| 币安 | 按订单号查，查到它结束为止。查不到就等过请求的 5 秒有效期再加 1 秒，那以后币安不再受理它 |
| Hyperliquid | 平仓单没有编号可查，但是带 5 秒有效期。只要有一个没平成，就等 6 秒再返回 |
| Uniswap | 客户端把每笔交易先写进流水文件，等到有回执才返回。每次看账户之前，先把流水里没写上结果的那笔查清 |

返回之后一律重新看持仓，再决定要不要接着平。只减仓的单也保证多发一张不会把仓位开反。

**对手单不够，才放宽价格带。** 从 0.5% 开始，每次翻倍，到 5% 为止。只有单子真的进了撮合、价格带以内没吃够，才翻倍（链上是价格跑出了保护价、过期或者回滚）。单子被拒、没发出去，跟价格没有关系：这时也放宽，等交易所恢复了，第一张成交的单就在最差的价格上。

**解锁马上停手。** 误触发时，人最想做的就是止住它。reset 回答 200 之后，不会再发新的平仓单：还在本地排队的拿回来，后面的品种不再发。已经发出去的收不回来。

**解锁要口令，触发不要。** 命令端口只听本机，但是本机上每个用户都连得到。trader 那个用户被攻破以后，只要每隔几秒发一次 reset，守护就永远攒不够「连着两次越线」，等于被悄悄关掉。所以守护每次启动随机生成一个口令，写进自己目录下的 `reset_token`，权限 600，只有它自己和 root 读得到，reset 不带就拒绝，什么都不动。trip 不要口令：多触发一次只会更安全，急的时候也不该先去找口令。
没有按来源 IP 或者进程去认：都是 127.0.0.1，分不出是谁。口令放在文件里而不是配置里，是因为它不用人记，换一次启动就换一个。

**订单号分段。** 守护的号最高位是 1，后面是微秒时间。trader 的号高 32 位是启动时的秒数，2038 年之前最高位都是 0。所以两边不会撞，守护重启后时间更晚，也不会和自己撞，不用存盘。

**币安的品种规则直接问交易所。** 要平的可能是配置里没有的品种，而且不能因为一份旧文件里的步长不对，平仓单一直被拒。拉不到就一秒后再拉，因为没有它一张平仓单也发不出去；被限频了就照交易所说的时间等。看账户、列挂单、撤单都不用这张表，按 8 位小数读。这样交易所调了步长，留在盘口上的老单子也看得懂、撤得掉。限价还要夹在交易所允许的范围里：BTCUSDT 只收标记价上下 3% 以内的单，留一成余量，最多用 2.7%。

**平时就核对动不动得了手。** Key 过期、权限被改、账户变成双向持仓、gas 不够，平时都看不出来，真出事才发现就晚了。所以启动时和每小时核对一次，不过就告警，每分钟重试。

**几个 Hyperliquid 账户，额度要够它们一起锁住。** 它们共用一份限频，锁着的账户要列挂单，一次 20 权重，查账户只要 2。所以确认没有挂单也没有持仓之后，30 秒才列一次；持仓还是每一轮都看，一冒出持仓就马上再列。配置里的额度不够全部账户同时锁住、同时核对，就拒绝启动，并说出至少要多少：默认 5 秒的间隔，每个账户 248，有子账户的 368。

## 怎么用

```
risk_guard --config /etc/quant/guard.json --check     检查配置、凭证、存盘文件、流水文件，不联网
risk_guard --config /etc/quant/guard.json --dry-run   真的查，越线只写日志。不开端口，不存盘
risk_guard --config /etc/quant/guard.json
```

`--check` 会把启动时要建的客户端都建一遍再扔掉，所以它说没问题，启动就不会因为这些文件的内容再被拒绝。流水文件用的是拷贝，正式的守护开着时也能跑。它不试端口，也不试目录能不能写。

上线前先跑 `--dry-run`，日志里每次查询一行：权益、参照点、持仓。有 Uniswap 账户时要先停掉正式的守护，两个进程不能共用一份流水文件；而且要用守护自己的系统用户跑，否则建出来的流水文件它打不开。

凭证：

- 币安：单独一套 Key，只给合约交易权限，不给提币，绑定出口 IP。
- Hyperliquid：单独一个 API 钱包。和 trader 共用会抢 nonce。
- Uniswap：链上没有「只能交易」的钥匙，只能用同一个钱包的私钥，单独放一份文件。所以地址里只放愿意亏掉的钱，超过 `max_funds` 会告警。

解锁的顺序：先查清原因，再 reset 守护，然后重启 trader，等它接管完，最后在 trader 里恢复账户：

```
deploy/qctl.sh --host T reset --scope account:7
ssh T systemctl restart quant-trader
deploy/qctl.sh --host T resume --scope account:7
```

中间要重启，是因为仓位是守护平掉的，trader 本地记的还是原来的持仓。两边对不上，它就一直停着，直接恢复会马上又锁上；重启才会按交易所的实际持仓接管。

`qctl.sh` 会自己去读口令。手工发的话，在交易机上用 root（口令走标准输入，别的用户用 `ps` 看不到）：

```
printf '{"cmd":"reset","scope":"account:7","token":"%s"}' "$(cat /var/lib/quant-guard/reset_token)" |
    curl -H 'Content-Type: application/json' -d @- http://127.0.0.1:8089/cmd
```

**出入金之后都要 reset 一次。** 守护分不清亏损和出金。入金之后不 reset，参照点偏低，要先亏掉入的那部分才会触发。大额出金会直接触发，所以先停策略、平掉仓位再转，触发后没有东西可平，确认之后 reset。trader 那边怎么放开，见 `trade-host.md`「出入金」。

退出：SIGTERM 直接退出，不平仓。锁着时重启，起来接着清。

## 已知限制

- 最快也要两次查询才动手，默认约 5 到 10 秒。它防的是慢慢失控，不防瞬间的跳空。
- 只看得到这几样：币安 U 本位合约账户、Hyperliquid 主交易区的永续、Uniswap 那一个池子。Hyperliquid 的现货和别的交易区，守护看不见。
- 人工触发、解锁时，如果正在等交易所回答，要先等到这个回答，或者它超时。Hyperliquid 平仓平到一半解锁，还要等 6 秒，等发出去的单过了有效期，才接着查账户。
- 锁着又没事的 Hyperliquid 账户，新冒出来的挂单最晚 30 秒才撤。它要是成交了，持仓 5 秒左右就会看见、平掉。
- 币安平得了代码是字母和数字的 USDT 本位合约。交割合约、USDC 本位、中文名的品种看得见，会触发，但是平不了，会一直告警，要人去平。
- 币安的条件单（止损、止盈）不在挂单列表里，撤不到。它触发后开出来的仓位，下一轮会被清掉。
- 币安把步长调大之后，剩下不到一个新步长的零头平不掉，会一直告警，要人处理。
- Uniswap 的流水写不进去时，客户端不肯发交易，所以盘满着的时候，链上这个账户平不了。盘好了会自己接着平，不用重启。
- 拿下 trader 那个用户的人解不开守护的锁，但是还能让它看不见：同一个 IP 的限频是共用的，把额度刷光，守护也查不到账户。它不会因此平仓，会一直响铃告警。根上要给守护单独一个出口 IP，没有做。
- 同一个 IP 的限频和 trader 共用。锁着的币安账户每 5 秒约 50 权重，一分钟约 600，总额是 2400。账户多了要调大间隔。
- 参照点只认交易所的时间。交易所真的报错日期、报到了未来，参照点会停在那天，要 reset。
- 守护自己和 trader 在同一台机器上，机器没了两个都没了。那时靠交易所那边的死人开关撤单，但是没有人平仓。

## 怎么验证的

没有接过真的交易所，也没有上过测试网。下面全部用本机的假服务，不联网。

逻辑用一个照剧本回答的假账户测；三家适配对着各家自己的假交易所、假链测；最后用真的可执行文件对着假链跑完整的一遍。

| 场景 | 测试 |
|---|---|
| 没越线，什么都不做 | `GuardTest.QuietWithinLimits` |
| 亏到 5%：先存盘、再撤单、平仓、归零、一直锁着 | `GuardTest.LossTripsLocksThenFlattens` |
| trader 不听话，反复冒出新的单和持仓 | `GuardTest.KeepsClearingWhatTheTraderAdds`、`TellsTraderToHalt` |
| 流动性差，价格带逐步放宽，到顶之后还在试 | `GuardTest.WidensBandUntilTheCap` |
| 只成交一部分、下单出错、撤单失败、平仓之后查不到 | `GuardTest.PartialFillsAndErrorsAreRetried` |
| 下单没有回音：查清之前不重发 | `BinanceVenue.UnknownOrderIsResolvedNotResent`、`LostOrderIsGivenUpOnlyAfterItExpires`、`HyperliquidVenue.WaitsOutTheExpiryBeforeReturning`、`UniswapVenue.PicksUpTheTradeLeftByTheLastRun` |
| 重启后锁还在、参照点还在 | `GuardTest.RestartKeepsLockAndReference` |
| 跨日、时钟回拨、停了几天再启动 | `GuardTest.ReferenceFollowsTheExchangeDay`、`OldReferenceIsNotUsed` |
| 查不到：只告警，越报越重；间隔长不误报；一次都没查到不说自己是好的 | `GuardTest.QueryFailuresOnlyAlarm`、`LongIntervalIsNotAnOutage`、`NotOkBeforeTheFirstAnswer` |
| 单次异常值，隔开的两次异常值，两次越线中间夹一次失败 | `GuardTest.OneOddReadingIsIgnored`、`FailedQueryBetweenTwoBreachesStillTrips` |
| 单子没进撮合，不放宽价格带 | `GuardTest.BandStaysWhenNoOrderReachedTheBook`、`BinanceVenue.OnlyAnUnfilledOrderIsThin` |
| 通知 trader 没成功，接着通知 | `GuardTest.KeepsTellingTheTraderUntilItAnswers` |
| 人工触发、解锁 | `GuardTest.ManualTripActsAtOnce`、`ResetUnlocksAndTakesNewReference`、`ResetForgetsHalfFinishedDecisions` |
| 不带口令、口令不对的 reset 一直发，照样触发平仓；口令文件只有自己读得到，`/state` 里看不到 | `GuardTest.FloodOfResetsWithoutTheTokenDoesNotHoldItBack` |
| 平到一半解锁，后面的不再发 | `GuardTest.ResetStopsTheRoundInProgress`、`BinanceVenue.ResetStopsBetweenOrders`、`HaltTakesBackTheQueuedOrder`、`HyperliquidVenue.HaltStopsBetweenOrders`、`UniswapVenue.HaltStopsBeforeTheSwapIsSigned` |
| 核对卡住，查账户和平仓照常 | `GuardTest.StuckCheckDoesNotBlindTheAccount`、`BinanceVenue.StuckSymbolTableDoesNotDelayATrip` |
| 币安品种表拉不到、被限频、步长变了 | `BinanceVenue.FailedTableIsFetchedAgainSoon`、`BannedTableIsLeftAloneUntilTheBanEnds`、`FinerThanTheCurrentStepIsStillHandled` |
| 卖掉了但盘满、结果没记下来，盘好了接着平 | `UniswapVenue.RecoversAfterTheDiskWasFull`、`ReopensTheJournalAfterARejection` |
| 一个账户卡住，另一个照常 | `GuardTest.AccountsDoNotBlockEachOther` |
| 存不了盘：照样平仓，盘好了自己补上；人工触发时要说出来 | `GuardTest.UnwritableDiskDoesNotStopFlattening`、`ManualTripReportsAnUnwritableDisk` |
| 配置、凭证、存盘、流水不对：`--check` 和启动都拒绝，退出码 2；没料到的错，退出码 3 | `GuardProcess.ExitCodes`、`GuardMarks.RoundTripAndCorruptFiles`、`GuardExit.UnexpectedErrorExitsWithThree` |
| 真的可执行文件：演练、触发、清空、退出、重启、解锁，systemd 通知 | `GuardProcess.WholeLifeAgainstAFakeChain` |

另外把代码故意改坏，看测试会不会变红。写完时做了一遍，按审查意见修完之后又做了一遍，改坏的都有测试变红：例如只看一次就触发、查不到时接着下单、把只减仓去掉、解锁之后接着平、不核对口令、品种表拉不到就等一分钟。

Hyperliquid 的额度是手工模拟核对的：对着假交易所跑 8 分钟，额度按最低要求配，两个账户锁一个、三个账户锁两个，第一分钟之后每个账户都是 5 秒查一次，第一分钟里最长隔 7.1 秒。额度给到不够的 400、三个账户，最长隔 45.6 秒，这种配置现在会拒绝启动。这个没有留成测试。

币安品种表的解析，用 2026 年 12 月从公开接口存下来的那份核对过，914 个 USDT 本位永续的规则都看得懂。

## 面试追问

**为什么不直接在 trader 里加一条规则？**
这条规则已经有了。守护防的是 trader 本身出错：线程卡死、状态算错、有人改坏了代码。所以它必须是另一个进程、另一套 Key，持仓只信交易所。它不链接 trader 的代码，同一个 bug 不会在两边一起出现。请求客户端是共用的，那里的 bug 两边都会受影响，这是为了少写一遍签名和解析，付出的代价。

**交易所连不上，越线了也不平，合理吗？**
连不上的时候平仓单多半也发不出去。真正要避免的是另一种情况：查询偶尔失败，就按旧的持仓乱平。所以这里只告警，时间越长越重，由人决定。

**平仓单超时了，怎么保证不会平两次？**
先弄清那张单的结果，再看一次持仓，然后才下新单。币安按订单号查；Hyperliquid 等单子的有效期过去；Uniswap 看回执。再加上只减仓，就算判断错了，最多是多发一张被拒的单，不会开出反向仓位。

**价格带为什么要有上限？**
不设上限等于市价单，行情断层时会成交在离谱的价格。上限以内一直平不掉，就一轮接一轮地试、一直告警，让人来看。这是在「平掉」和「别被宰」之间选了一个折中。

**trader 还活着，和守护抢着下单怎么办？**
守护触发时先请 trader 停机，但不指望它听话。锁住以后每一轮都撤单、看持仓，冒出来就清掉。Uniswap 两边用同一个钱包，也就共用 nonce，两笔只有一笔能上链；没抢到的那次收到「nonce 被占了」，看一眼余额再来。

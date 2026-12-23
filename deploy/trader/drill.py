"""演练里能在本机自动跑的部分：真的 trader 程序，假的行情，模拟账户。不联网，不下真单。

    uv run python -m deploy.trader.drill            全部，约三分钟，打出一张 Markdown 表
    uv run python -m deploy.trader.drill 磁盘        只跑名字里有这几个字的

先编好 build/release。数据库那一项要 QUANT_DATABASE_URL 指向本机的 Postgres。
要真机、测试网才能做的，在 drills.md 里，那里也写了每一项为什么期望看到这个。
"""

import hashlib
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.parse import quote

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build/release"
TRADER = BUILD / "apps/trader/trader"
MONEY = 10**8

# 最小的策略模块：每分钟给同一个目标，1 号品种占一半资金。
# 由 apps/trader/test/world.hpp 里 constant_strategy 那段 WAT 编出来，用 wasmtime 的 wat2wasm 转的
HOLD = bytes.fromhex(
    "0061736d01000000010a026000017f60017f017f030504000100010503010001073a05066d656d6f727902000771735f73706563000008"
    "71735f696e70757400010c71735f70616e69635f62756600020971735f6f6e5f62617200030a3a04040041000b05004180010b050041c0"
    "000b27004200420052418001290300420059710440000b41900444000000000000e03f3903004180040b0b34020041000b180200000001"
    "00000001000000010000000000000001000000004180040b1001000000000000000100000000000000"
)
# 同一个模块，「从什么时候开始崩」这个常数在两处，从 0（不崩）改成 1，就是每次都崩
TRAP = HOLD[:115] + b"\1" + HOLD[116:126] + b"\1" + HOLD[127:]


class Failed(Exception):
    pass


def until[T](what: str, probe: Callable[[], T], seconds: float = 100) -> T:
    """等到 probe 给出真值。策略每分钟整点才被叫醒一次，所以默认要等得住一分多钟。"""
    deadline = time.monotonic() + seconds
    while not (value := probe()):
        if time.monotonic() > deadline:
            raise Failed(f"等了 {seconds:g} 秒也没等到：{what}")
        time.sleep(0.05)
    return value


def check(ok: object, what: str) -> None:
    if not ok:  # 不用 assert：带 -O 跑会被去掉
        raise Failed(what)


class Trader:
    """一个真的 trader 进程，和它的一整套目录。账户 101、102 都是模拟的。"""

    def __init__(self, root: Path, account: dict | None = None, **config):
        self.root, self.process = root, None
        root.mkdir(parents=True, exist_ok=True)
        c = json.loads((REPO / "config/trader.example.json").read_text())
        c |= {f"{d}_dir": str(root / d) for d in ("strategies", "state", "record", "results")}
        c |= {"refdata": str(root / "refdata.json"), "admin_port": 0, "min_free_gb": 0, "history_minutes": 60, "bar_wait_seconds": 1}  # fmt: skip
        # 写死假行情：样例配置里可能是真的交易所
        c["venues"] = [{"name": "binance_um", "gateway": "fake", "options": {"poll_ms": 200}, "cpu": -1}]  # fmt: skip
        a = c["accounts"][0] | {"algo": "immediate"} | (account or {})
        c["accounts"] = [a, a | {"account_id": 102}]
        (root / "trader.json").write_text(json.dumps(c | config))
        ref = {"id": 1, "venue": "binance_um", "kind": "perp", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3, "tick": "0.10",
               "lot": "0.001", "min_notional": "50", "maker_fee": "0.0002", "taker_fee": "0.0005", "slippage": "0.0002"}  # fmt: skip
        (root / "refdata.json").write_text(json.dumps({"instruments": [ref]}))
        (root / "strategies/strategies.d").mkdir(parents=True, exist_ok=True)
        (root / "strategies/demotions").mkdir(exist_ok=True)

    def __enter__(self) -> "Trader":
        return self

    def __exit__(self, *_) -> None:
        if self.process and self.process.poll() is None:
            self.process.kill()
            self.process.wait()

    def deploy(self, strategy: int, account: int = 101, wasm: bytes = HOLD) -> None:
        d = self.root / f"strategies/strategies.d/{strategy}"
        d.mkdir()
        (d / "strategy.wasm").write_bytes(wasm)
        manifest = {"candidate_id": strategy, "strategy_id": strategy, "sha256": hashlib.sha256(wasm).hexdigest(), "stage": "PAPER",
                    "account_id": account, "mode": "paper", "capital": 10_000 * MONEY, "leverage_bp": 10_000, "instruments": [1]}  # fmt: skip
        (d / "manifest.json").write_text(json.dumps(manifest))

    def start(self, **env: str) -> "Trader":
        self.log = self.root / f"trader-{time.monotonic_ns()}.log"
        with open(self.log, "w") as f:
            self.process = subprocess.Popen([TRADER, "--config", self.root / "trader.json"], stderr=f, env=os.environ | env)  # fmt: skip
        found = until("进程起来", lambda: self.process.poll() is not None or re.search(r"127\.0\.0\.1:(\d+)\n", self.log.read_text()), 30)  # fmt: skip
        if found is True:
            raise Failed(f"trader 没起来，退出码 {self.process.returncode}：{self.log.read_text()[-500:]}")  # fmt: skip
        self.port = int(found[1])
        return self

    def stop(self, sig: signal.Signals = signal.SIGTERM) -> int:
        self.process.send_signal(sig)
        return self.process.wait(timeout=30)

    def http(self, path: str, body: dict | None = None) -> str:
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}/{path}")
        if body is not None:
            r.data, r.headers = json.dumps(body).encode(), {"Content-type": "application/json"}
        with urllib.request.urlopen(r, timeout=5) as answer:
            return answer.read().decode()

    def cmd(self, cmd: str, scope: str) -> None:
        self.http("cmd", {"cmd": cmd, "scope": scope})

    def state(self) -> dict:
        return json.loads(self.http("state"))

    def account(self, account: int = 101) -> dict:
        return next((a for a in self.state()["accounts"] if a["account_id"] == account), {})

    def recovered(self) -> "Trader":
        """等重启后的接管做完。在那之前持仓还没从场所读回来，看到的是空的。"""
        until("接管完", lambda: self.account().get("phase", "reconciling") != "reconciling", 30)
        return self

    def saved(self, scope_id: int) -> None:
        """熔断先生效、下一个 10 毫秒节拍才存盘。要演练的是「存下的不丢」，所以等落盘了再杀。"""
        path = self.root / "state/state.json"
        until("熔断存盘", lambda: any(c["id"] == scope_id for c in json.loads(path.read_text())["circuits"]), 5)  # fmt: skip

    def position(self, account: int = 101) -> str:
        """持仓，没有或者是 0 都返回空串。"""
        held = [p["position"] for p in self.state()["positions"] if p["account_id"] == account]
        return held[0] if held and float(held[0]) else ""

    def metric(self, name: str) -> float:
        """一个指标，写全标签；写名字就是所有标签里最大的那个。"""
        rows = re.findall(rf"^{re.escape(name)}(?:\{{.*\}})? (\S+)$", self.http("metrics"), re.M)
        check(rows, f"/metrics 里没有 {name}")
        return max(map(float, rows))

    def lines(self, kind: str) -> list[dict]:
        """结果文件里的某一种行。最后半行还没写完，不算。"""
        text = "".join(p.read_text().rpartition("\n")[0] + "\n" for p in sorted((self.root / "results").glob("*.jsonl")))  # fmt: skip
        return [r for r in map(json.loads, filter(None, text.splitlines())) if r["t"] == kind]


DRILLS: list[tuple[str, Callable]] = []


def drill(name: str):
    def add(f):
        DRILLS.append((name, f))
        return f

    return add


@drill("换版本：正常停下再起来")
def restart(root: Path) -> str:
    with Trader(root) as t:
        t.deploy(3)
        held = until("有持仓", t.start().position)
        check(t.stop() == 0, "SIGTERM 之后退出码不是 0")
        check(t.start().recovered().position() == held, "重启后持仓变了")
        check(len(t.lines("fill")) == 1, "停下和起来的时候成交了")
        return f"退出码 0；停前停后都持有 {held} BTC，没有多出成交"


@drill("杀 trader")
def kill(root: Path) -> str:
    with Trader(root) as t:
        t.deploy(3)
        held = until("有持仓", t.start().position)
        t.cmd("halt", "account:101")
        until("停机生效", lambda: t.account()["state"] == "halted", 5)
        t.saved(101)
        check(t.stop(signal.SIGKILL) == -signal.SIGKILL, "没被杀掉")
        begin = time.monotonic()
        t.start()
        took = time.monotonic() - begin
        check(t.recovered().position() == held, "重启后持仓变了")
        check(t.account()["state"] == "halted", "人工停机没留住")
        return f"SIGKILL 后 {took:.1f} 秒内又能应答；{held} BTC 和人工停机都在"


@drill("进程卡死")
def hang(root: Path) -> str:
    with Trader(root) as t, socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as systemd:
        # 路径有长度上限，不能放在 root 里
        with tempfile.TemporaryDirectory(dir="/tmp") as d:
            systemd.bind(f"{d}/notify")
            systemd.settimeout(10)
            t.start(NOTIFY_SOCKET=f"{d}/notify")
            until("READY", lambda: b"READY=1" in systemd.recv(4096), 10)
            for _ in range(3):
                until("喂狗", lambda: b"WATCHDOG=1" in systemd.recv(4096), 10)
            t.process.send_signal(signal.SIGSTOP)
            systemd.settimeout(0.5)
            try:
                while True:  # 停住之前已经发出来的
                    systemd.recv(4096)
            except TimeoutError:
                pass
            systemd.settimeout(5)
            try:
                raise Failed(f"停住以后还在喂狗：{systemd.recv(4096)}")
            except TimeoutError:
                pass
            t.stop(signal.SIGKILL)  # systemd 10 秒没等到就会这么做
        t.start()
        return "停住后 5 秒没有再喂狗（真机上 systemd 在第 10 秒杀掉重启）；重启正常"


def rule(reason: str, state: str, **account) -> Callable:
    def run(root: Path) -> str:
        with Trader(root, account) as t:
            t.deploy(3)
            t.start()
            c = until(f"触发 {reason}", lambda: next((c for c in t.state()["circuits"] if c["reason"] == reason), None))  # fmt: skip
            check(c["latched"] == state, f"应该锁在 {state}，实际是 {c}")
            t.saved(int(c["scope"].split(":")[1]))
            t.stop(signal.SIGKILL)
            t.start()
            until("重启后熔断还在", lambda: any(c["latched"] == state for c in t.state()["circuits"]), 5)  # fmt: skip
            return f"{c['scope']} 锁在 {state}，原因 {reason}；重启后还锁着"

    return run


# 阈值调到比开仓的手续费和滑点还小，一成交就触发
drill("风控规则：当日亏损")(rule("day_loss", "reduce_only", day_loss="0.0001", drawdown="0.9"))
drill("风控规则：回撤")(rule("drawdown", "halted", day_loss="0.9", drawdown="0.0001"))
drill("风控规则：资金上限（链上地址用）")(rule("wallet_funds", "reduce_only", max_funds="100"))


@drill("运维命令")
def operator(root: Path) -> str:
    with Trader(root) as t:
        t.deploy(3)
        until("有持仓", t.start().position)
        t.cmd("flatten", "strategy:3")
        until("平掉", lambda: not t.position(), 10)
        fills = t.metric("quant_trader_fills_total")
        now = int(time.time() // 60)
        until("过一个整分钟", lambda: time.time() // 60 > now and time.time() % 60 > 3, 70)
        check(not t.position() and t.metric("quant_trader_fills_total") == fills, "平仓锁着的时候又开仓了")  # fmt: skip
        t.cmd("resume", "strategy:3")
        until("放开以后重新建仓", t.position)
        return "flatten 平掉并锁住，过了一个整分钟也没有再开；resume 之后下一分钟重新建仓"


@drill("策略崩溃")
def trap(root: Path) -> str:
    with Trader(root) as t:
        t.deploy(3, 101, TRAP)
        t.deploy(4, 102, HOLD)
        t.start()
        c = until("崩掉的那个被停", lambda: next((c for c in t.state()["circuits"] if c["reason"] == "strategy_trap"), None))  # fmt: skip
        until("另一个照常建仓", lambda: t.position(102))
        check(c["scope"] == "strategy:3", f"停错了：{c}")
        check(t.account(102)["state"] == "active", "没崩的那个也被停了")
        return "只有崩掉的那个锁在 reduce_only，另一个同一分钟照常建仓"


@drill("策略下线")
def retire(root: Path) -> str:
    with Trader(root) as t:
        t.deploy(3)
        until("有持仓", t.start().position)
        shutil.rmtree(root / "strategies/strategies.d/3")
        until("平完并卸载", lambda: not t.account(), 60)
        kinds = [e["kind"] for e in t.lines("event")]
        fills = t.lines("fill")
        check(sum(f["side"] * f["qty"] for f in fills) == 0, "没有平干净就卸载了")
        check(kinds.index("strategy_retiring") < kinds.index("strategy_unloaded"), "顺序不对")
        return "目录删掉后先平仓，平完才卸载"


@drill("磁盘：低于录制的下限")
def recording(root: Path) -> str:
    with Trader(root, min_free_gb=100_000) as t:
        t.deploy(3)
        t.start()
        until("录制停下", lambda: t.metric("quant_trader_recorder_stopped") == 1, 10)
        until("交易照常", t.position)
        return "只停录制（quant_trader_recorder_stopped=1），照常建仓"


@drill("磁盘：真的写满")
def full_disk(root: Path) -> str:
    """用一个几 MB 的磁盘镜像。写满时 trader 的核心日志写不进去，它会退出，所以看的是退出和腾出空间以后。"""
    if sys.platform != "darwin":
        raise Failed("只写了 Mac 上的做法（hdiutil）")
    root.mkdir(parents=True)
    image, disk = root / "d.dmg", root / "disk"
    subprocess.run(["hdiutil", "create", "-quiet", "-size", "24m", "-fs", "HFS+", "-volname", "quant-drill", image], check=True)  # fmt: skip
    subprocess.run(["hdiutil", "attach", "-quiet", "-nobrowse", "-mountpoint", disk, image], check=True)  # fmt: skip
    try:
        with Trader(root / "t", state_dir=str(disk / "state"), results_dir=str(disk / "results"), record_dir=str(disk / "record")) as t:  # fmt: skip
            t.deploy(3)
            held = until("有持仓", t.start().position)
            with open(disk / "ballast", "wb", buffering=0) as f:
                for size in (1 << 16, 1):
                    try:
                        while f.write(bytes(size)):
                            pass
                    except OSError:
                        pass
            code = until("trader 有反应", lambda: t.process.poll(), 90)
            why = t.log.read_text().strip().splitlines()[-1]
            check(code == 3, f"退出码应该是 3（要求重启），实际是 {code}：{why}")
            try:
                t.start()
                stuck = False
            except Failed:
                stuck = True
            if not stuck:
                t.stop(signal.SIGKILL)
            (disk / "ballast").unlink()
            check(t.start().recovered().position() == held, "腾出空间以后持仓对不上")
            return f"退出码 3，日志：「{why.rsplit('：', 1)[-1]}」；{'没腾出空间之前起不来' if stuck else '没腾出空间时能起来'}；腾出以后 {held} BTC 还在"  # fmt: skip
    finally:
        subprocess.run(["hdiutil", "detach", "-quiet", "-force", disk], check=False)


@drill("数据库断开")
def database(root: Path) -> str:
    import psycopg  # 只有这一项用

    from research.registry import store

    url = os.environ.get("QUANT_DATABASE_URL")
    check(url, "要设置 QUANT_DATABASE_URL")
    schema = f"drill_{uuid.uuid4().hex[:12]}"
    with psycopg.connect(url, autocommit=True) as conn:
        conn.execute(f"create schema {schema}")
        try:
            conn.execute(f"set search_path to {schema}")
            store.init_schema(conn)
            conn.execute((REPO / "research/live/schema.sql").read_text())
            good = f"{url}{'&' if '?' in url else '?'}options={quote(f'-csearch_path={schema}')}"
            bad = "postgresql://nobody@127.0.0.1:1/none?connect_timeout=2"

            def run(module: str, folder: str, db: str) -> int:
                return subprocess.run([sys.executable, "-m", f"research.live.{module}", root / folder], cwd=REPO,
                                      env=os.environ | {"QUANT_DATABASE_URL": db}, capture_output=True).returncode  # fmt: skip

            def rows() -> int:
                return sum(conn.execute(f"select count(*) from live_{t}").fetchone()[0] for t in ("fill", "equity", "event"))  # fmt: skip

            with Trader(root) as t:
                t.deploy(3)
                t.start()
                check(run("pull", "strategies", bad) != 0, "连不上还说拉策略成功")
                check(run("ship", "results", bad) != 0, "连不上还说灌库成功")
                until("库断着，策略照常建仓", t.position)
                check(t.account(), "策略被删了")
                until("记下成交", lambda: t.lines("fill"), 10)
                t.stop()
                wrote = sum(len(t.lines(k)) for k in ("fill", "equity", "event"))
                check(run("ship", "results", good) == 0, "接上以后灌不进去")
                first = rows()
                check(run("ship", "results", good) == 0 and rows() == first, "再灌一遍多出来了")
                check(first == wrote, f"文件里 {wrote} 行，库里 {first} 行")
                return f"断着时两个小程序都非零退出，策略照常建仓；接上后 {wrote} 行全部进库，再灌一遍不重复"
        finally:
            conn.execute(f"drop schema {schema} cascade")


# 已有的测试就是照着这些情形写的：假交易所、假链、能拨的时钟。这里点名跑一遍，不重写。
def tests(program: str, names: str) -> Callable:
    def run(root: Path) -> str:
        root.mkdir(parents=True)
        report = root / "report.json"
        r = subprocess.run([BUILD / program, f"--gtest_filter={names}", f"--gtest_output=json:{report}"],
                           cwd=root, capture_output=True, text=True, timeout=300)  # fmt: skip
        check(r.returncode == 0, r.stdout[-800:])
        ran = json.loads(report.read_text())["tests"]
        # 改了名字的测试不会报错，只会一条都不跑，所以逐个点名核对
        seen = [c["name"] for s in json.loads(report.read_text())["testsuites"] for c in s["testsuite"]]  # fmt: skip
        for want in names.split(":"):
            tail = re.escape(want.strip("*").split(".", 1)[-1].split("/")[0]).replace(r"\*", ".*")
            check(any(re.match(tail, s) for s in seen), f"没有这条测试了：{want}")
        return f"{ran} 条测试通过"

    return run


BINANCE, HYPERLIQUID, UNISWAP = (
    f"libs/venues/{d}/{d}_test" for d in ("binance", "hyperliquid", "uniswap_v3")
)
for _name, _program, _names in (
    ("时钟回拨", "apps/trader/trader_test", "EndToEnd.ClockJumpingBackEndsTheProcess"),
    ("断网、交易所断连：交易进程", "apps/trader/trader_test", "EndToEnd.OutageStopsOrdersAndMissesNoBar:EndToEnd.AnExitSignalDuringAnOutageIsStillCarriedOut:EndToEnd.ALongOutageIsCaughtUpMinuteByMinute"),
    ("断网、交易所断连：币安", BINANCE, "*.MarketReconnectFillsTheGap*:*.FillsWhileUserStreamDownAreRecovered*:*.MaintenanceIsUnavailable*:*.BannedIpIsUnavailable*:*.DeadManSwitchFailureIsVisible*"),
    ("断网、交易所断连：Hyperliquid", HYPERLIQUID, "HyperliquidGateway.ReconnectFillsMissedBars:HyperliquidGateway.FillsDuringDisconnectAreRecovered:HyperliquidGateway.SlowCancelAllReportsUnavailable"),
    ("行情陈旧", "libs/md/md_test", "StalenessTest.*"),
    ("行情陈旧：只许减仓", "libs/oms/oms_test", "Reject.StaleMarketDataNeverForcesReduceOnly:Clamp.StaleMarketDataBehavesLikeReduceOnlyAndClearsByItself:Live.EitherFeedGoingQuietCountsAsStale"),
    ("风控规则：下单前的每一条", "libs/risk/risk_test", "Risk.*:OrderWindow.*"),
    ("风控规则：运行中的每一条", "libs/risk/risk_test", "Realtime.*:Circuits.*"),
    ("风控规则：在订单管理里真的生效", "libs/oms/oms_test", "Live.*:Reconcile.APersistentDifferenceHaltsTheAccountAndChangesNothing:Timeout.OrderThatTheVenueNeverSawForcesReduceOnly:Reject.RiskRejectsAreCountedAndEventuallyForceReduceOnly"),
    ("链上：节点断开或落后", UNISWAP, "ClientTest.SurvivesNodeOutage:ClientTest.NoNodeMeansRejected:ClientTest.IgnoresNodesBehindOurLastFill:ClientTest.StaleHeadIsRefused:GatewayTest.MarketDataSurvivesOutage"),
    ("链上：定序器停了", UNISWAP, "GatewayTest.HaltedChainIsUnavailable"),
    ("链上：交易卡住、替换、重启时在途", UNISWAP, "ClientTest.StuckTransactionIsRepricedInPlace:ClientTest.BumpsStopAtTheFeeCap:ClientTest.ExpiresThenNextOrderReplacesIt:ClientTest.ResumesInFlightTransactionAfterRestart:GatewayTest.RestartWithOrderInFlight"),
):  # fmt: skip
    drill(_name)(tests(_program, _names))


def main(argv: list[str]) -> int:
    if len(argv) > 1 or argv[:1] in (["-h"], ["--help"]):
        print(__doc__)
        return 2
    chosen = [d for d in DRILLS if not argv or argv[0] in d[0]]
    if not chosen or not TRADER.exists():
        print("没有叫这个名字的演练" if not chosen else f"先编好 {TRADER}", file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory(prefix="quant-drill-") as root:

        def run(i: int) -> tuple[str, bool, str, float]:
            name, f = chosen[i]
            begin = time.monotonic()
            try:
                ok, seen = True, f(Path(root) / str(i))
            except (Failed, OSError, subprocess.SubprocessError, urllib.error.URLError) as e:
                ok, seen = False, f"{type(e).__name__}：{e}"
            return name, ok, seen.replace("\n", " ").replace("|", "\\|"), time.monotonic() - begin

        failed = 0
        print("| 演练 | 结果 | 看到什么 | 秒 |\n|---|---|---|---|")
        with ThreadPoolExecutor(4) as pool:  # 大部分时间在等整分钟，一个个跑要十几分钟
            for name, ok, seen, seconds in pool.map(run, range(len(chosen))):
                print(f"| {name} | {'通过' if ok else '**没过**'} | {seen} | {seconds:.0f} |", flush=True)  # fmt: skip
                failed += not ok
    print(f"\n{len(chosen)} 项，没过 {failed} 项。", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

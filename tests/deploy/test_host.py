"""交易机的脚本和单元里，本机能查的部分。真的装上去要在交易机上验，见 docs/notes/trade-host.md 的检查单。"""

import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import time
from pathlib import Path

import pytest

from deploy.trader import cleanup, events, ready
from deploy.trader.drill import TRADER, Trader, until

REPO = Path(__file__).parents[2]
HERE = REPO / "deploy/trader"
SYSTEMD = HERE / "systemd"
SCRIPTS = [REPO / "deploy/qctl.sh", *HERE.glob("*.sh")]
SERVICES = sorted(SYSTEMD.glob("*.service"))
TIMED = ["cleanup", "events", "pull", "ship"]


@pytest.mark.parametrize("path", SCRIPTS, ids=lambda p: p.name)
def test_shell_scripts(path):
    subprocess.run(["bash", "-n", path], check=True)
    assert path.stat().st_mode & 0o111
    text = path.read_text()
    # bash 会把紧跟着的中文当成变量名的一部分，要写成 ${名字}
    assert re.findall(r"\$\w+[^\x00-\x7f]", text, re.A) == []
    if shutil.which("shellcheck"):
        subprocess.run(["shellcheck", "-S", "error", path], check=True)


# ---- systemd 单元 ----


def unit(path: Path) -> dict[str, list[str]]:
    """systemd 允许同一个键写多行，configparser 不允许，所以自己拆。"""
    out: dict[str, list[str]] = {}
    for line in path.read_text().splitlines():
        if line and line[0] not in "#[":
            key, value = line.split("=", 1)
            out.setdefault(key, []).append(value)
    return out


@pytest.mark.parametrize("name, user, port", [("trader", "quant-trader", "8088"), ("guard", "quant-guard", "8089")])  # fmt: skip
def test_the_two_programs_follow_the_convention(name, user, port):
    u = unit(SYSTEMD / f"quant-{name}.service")
    program = {"trader": "trader", "guard": "risk_guard"}[name]
    assert u["ExecStart"] == [f"/opt/quant/bin/{program} --config /etc/quant/{name}.json"]
    assert (u["User"], u["Type"], u["WatchdogSec"]) == ([user], ["notify"], ["10"])
    assert (u["Restart"], u["RestartPreventExitStatus"]) == (["always"], ["2"])
    mine, other = ("/var/lib/quant", "/var/lib/quant-guard")[:: 1 if name == "trader" else -1]
    assert (u["ReadWritePaths"], u["InaccessiblePaths"]) == ([mine], [other])
    assert u["LimitCORE"] == ["0"]  # 内存转储里有私钥
    # 策略沙箱要边编译边跑，开了这个 trader 起不来
    assert ("MemoryDenyWriteExecute" in u) == (name == "guard")
    assert port in (HERE / "activate.sh").read_text() and port in (REPO / "deploy/qctl.sh").read_text()  # fmt: skip


@pytest.mark.parametrize("path", SERVICES, ids=lambda p: p.name)
def test_every_service_is_locked_down(path):
    u = unit(path)
    # 只有重启 trader 的那个非得是 root，它只跑两条写死的命令
    assert u["User"] in ([["root"]] if path.stem == "quant-restart" else [["quant-trader"], ["quant-guard"]])  # fmt: skip
    assert u["ProtectSystem"] == ["strict"]
    assert u["NoNewPrivileges"] == u["ProtectHome"] == u["PrivateTmp"] == ["yes"]
    setup = (HERE / "setup.sh").read_text()
    made = set(re.findall(r"/var/lib/quant(?:-guard)?\b(?!/)", setup)) | {f"/var/lib/quant/{d}" for d in re.search(r"/var/lib/quant/\{([^}]*)\}", setup)[1].split(",")}  # fmt: skip
    for path_ in " ".join(u.get("ReadWritePaths", [])).split():  # 有一个不存在，单元就起不来
        assert path_ in made
    if path.stem not in ("quant-trader", "quant-guard"):
        # 和 trader 同一个用户，所以要另外挡住凭证
        assert "/etc/quant/secrets" in u["InaccessiblePaths"][0].split()


@pytest.mark.parametrize("name", TIMED)
def test_timed_jobs(name):
    u, t = unit(SYSTEMD / f"quant-{name}.service"), unit(SYSTEMD / f"quant-{name}.timer")
    # oneshot 没跑完时，定时器到点不会再起一个，所以不会重叠
    assert u["Type"] == ["oneshot"] and "TimeoutStartSec" in u and t["WantedBy"] == ["timers.target"]  # fmt: skip
    [command] = u["ExecStart"]
    if name in ("pull", "ship"):
        folder = {"pull": "strategies", "ship": "results"}[name]
        assert command == f"/opt/quant/venv/bin/python -m research.live.{name} /var/lib/quant/{folder}"  # fmt: skip
        assert (REPO / f"research/live/{name}.py").exists()
        assert u["EnvironmentFile"] == ["/etc/quant/sync.env"] and u["IPAddressDeny"] == ["any"]
    else:
        script = command.split()[1].removeprefix("/opt/quant/app/")
        assert (REPO / script).exists()
        # 清理不用联网，事件那个只问本机的 trader
        assert (u["PrivateNetwork"] if name == "cleanup" else u["IPAddressDeny"]) == ["yes" if name == "cleanup" else "any"]  # fmt: skip


def test_weekly_restart_stays_out_of_the_way(tmp_path):
    """撞上部署、trader 正好存不了盘、问不到它：都不重启。"""
    u, t = unit(SYSTEMD / "quant-restart.service"), unit(SYSTEMD / "quant-restart.timer")
    [lock] = re.findall(r"^log=(\S+)$", (HERE / "activate.sh").read_text(), re.M)
    assert u["ExecStart"] == [f"/usr/bin/flock -n -E 0 {lock} /usr/bin/systemctl try-restart quant-trader.service"]  # fmt: skip
    assert "flock -n 9" in (HERE / "activate.sh").read_text() and 'exec 9>>"$log"' in (HERE / "activate.sh").read_text()  # fmt: skip
    # 所有周期的 K 线都在 00:00 UTC 收，提前半小时
    assert (t["OnCalendar"], "Persistent" in t) == (["Sun *-*-* 23:30:30 UTC"], False)
    (tmp_path / "curl").write_text(f'#!/bin/bash\necho "$*" > {tmp_path}/args\ncat {tmp_path}/page\n')  # fmt: skip
    (tmp_path / "curl").chmod(0o755)
    ok = lambda: subprocess.run(shlex.split(u["ExecCondition"][0]), env=os.environ | {"PATH": f"{tmp_path}:/usr/bin:/bin"}, capture_output=True).returncode  # noqa: E731  # fmt: skip
    assert ok() == 1  # 没有应答
    name = "quant_trader_state_save_failing"
    assert f'one("{name}"' in (REPO / "apps/trader/admin.cpp").read_text()
    for value, code in (("0", 0), ("1", 1)):
        (tmp_path / "page").write_text(f"# TYPE {name} gauge\n{name} {value}\nquant_trader_x 0\n")
        assert ok() == code
    assert "http://127.0.0.1:8088/metrics" in (tmp_path / "args").read_text()


def test_events_file_is_where_node_exporter_looks():
    [*_, url, out] = unit(SYSTEMD / "quant-events.service")["ExecStart"][0].split()
    assert url == "http://127.0.0.1:8088/state"
    [_, command] = unit(SYSTEMD / "prometheus-node-exporter.conf")["ExecStart"]
    assert f"--collector.textfile.directory={Path(out).parent}" in command and out.endswith(".prom")


def test_nothing_listens_to_the_outside():
    for name, port in (("prometheus", 9090), ("prometheus-node-exporter", 9100)):
        assert f"--web.listen-address=127.0.0.1:{port}" in (SYSTEMD / f"{name}.conf").read_text()
    grafana = SYSTEMD / "grafana-server.conf"
    assert "GF_SERVER_HTTP_ADDR=127.0.0.1" in grafana.read_text()
    assert grafana.read_text() == (REPO / "deploy/research/systemd/grafana-server.conf").read_text()


@pytest.mark.skipif(not shutil.which("systemd-analyze"), reason="没有 systemd")
def test_systemd_knows_every_field(tmp_path):
    """程序没装，verify 总会有别的抱怨，只看写法上的。拼错的字段 systemd 只告警，不报错。"""
    r = subprocess.run(["systemd-analyze", "verify", *SERVICES, *SYSTEMD.glob("*.timer")], capture_output=True, text=True)  # fmt: skip
    assert not re.search(r"Unknown (key|lvalue|section)|Failed to parse|Invalid", r.stderr), r.stderr  # fmt: skip


def test_example_config_uses_the_agreed_paths():
    c = json.loads((HERE / "trader.example.json").read_text())
    assert c.keys() == json.loads((REPO / "config/trader.example.json").read_text()).keys()
    assert {c[f"{d}_dir"] for d in ("strategies", "state", "record", "results")} == {f"/var/lib/quant/{d}" for d in ("strategies", "state", "record", "results")}  # fmt: skip
    assert c["admin_port"] == 8088 and all(a["mode"] == "paper" for a in c["accounts"])
    # 策略自己在 on_bar 里攒的天数不算在声明的预热里。现有的里面 trend-cool 要得最多，满 176 天才有第一笔成交
    assert c["history_minutes"] >= 176 * 1440
    ref = json.loads((REPO / "config/trader.refdata.example.json").read_text())["instruments"]
    for v in c["venues"]:
        assert v["instruments"] and set(v["instruments"]) <= {i["id"] for i in ref if i["venue"] == v["name"]}  # fmt: skip
    # 清理要赶在 trader 自己停录制之前动手
    assert cleanup.MIN_FREE > c["min_free_gb"] * 2**30


def test_live_examples_do_not_reuse_the_paper_accounts():
    """一个编号只能是模拟或实盘中的一种。样例要是一样，照着抄就会把正在跑模拟盘的账户改成实盘。"""

    def ids(name: str) -> list[int]:
        return [a["account_id"] for a in json.loads((REPO / name).read_text())["accounts"]]

    live = ids("config/trader.live.example.json")
    assert ids("config/guard.example.json") == live  # 守护看的就是这几个
    assert not set(live) & {*ids("config/trader.example.json"), *ids("deploy/trader/trader.example.json")}  # fmt: skip


def test_the_real_trader_accepts_the_example(tmp_path):
    """场所和账户里面的字段，trader 加了、去掉了，上面都看不出来，照样例写的配置要到交易机上才被拒绝。"""
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    text = (HERE / "trader.example.json").read_text().replace("/var/lib/quant", str(tmp_path))
    text = text.replace("/etc/quant/refdata.json", str(REPO / "config/trader.refdata.example.json"))
    (tmp_path / "trader.json").write_text(text)
    r = subprocess.run([TRADER, "--config", tmp_path / "trader.json", "--check"], capture_output=True, text=True)  # fmt: skip
    assert r.returncode == 0 and "账户 101：binance_um，模拟" in r.stdout, r.stderr


# ---- 清理 ----

NOW = 1_800_000_000


def put(path: Path, age_days: float, size: int = 10) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"x" * size)
    os.utime(path, (NOW - age_days * cleanup.DAY,) * 2)
    return path


def files(root: Path) -> set[str]:
    return {str(p.relative_to(root)) for p in root.rglob("*") if p.is_file()}


def test_cleanup_keeps_what_it_must(tmp_path):
    keep = [
        put(tmp_path / "record/binance_um/market-new.rec", 13),
        put(tmp_path / "state/state.json", 400), put(tmp_path / "state/paper-101.json", 400), put(tmp_path / "state/loaded.json", 400),
        put(tmp_path / "journal/301.log", 400), put(tmp_path / "strategies/strategies.d/3/strategy.wasm", 400),
        # 第二旧的一次启动：有一个文件还新，全都留
        put(tmp_path / "state/core-200.rec", 40), put(tmp_path / "state/core-200.out", 5), put(tmp_path / "state/inputs/3-0a-200.log", 40),
        # 最后一次启动，跑了一年
        put(tmp_path / "state/core-1000.rec", 365), put(tmp_path / "state/core-1000.out", 365), put(tmp_path / "state/inputs/3-0a-1000.log", 365),
    ]  # fmt: skip
    gone = [
        put(tmp_path / "record/binance_um/market-old.rec", 15), put(tmp_path / "state/inputs/3-0a-999.log", 31),
        put(tmp_path / "state/core-999.rec", 31), put(tmp_path / "state/core-999.accounts.jsonl", 31), put(tmp_path / "state/core-999.out", 31),
    ]  # fmt: skip
    assert cleanup.cleanup(tmp_path, NOW, free=lambda _: 2 * cleanup.MIN_FREE) is None
    assert [p for p in keep if not p.exists()] == [] and [p for p in gone if p.exists()] == []


def test_cleanup_never_drops_results_that_are_not_in_the_database(tmp_path):
    results = tmp_path / "results"
    a, b, c, d = (put(results / f"{i}-000001.jsonl", 40) for i in range(1, 5))
    inode = lambda p: p.stat().st_ino  # noqa: E731
    free = {"free": lambda _: 2 * cleanup.MIN_FREE}
    cleanup.cleanup(tmp_path, NOW, **free)
    assert len(files(tmp_path)) == 4  # 从来没灌过
    progress = {a.name: {"inode": inode(a), "offset": 10}, b.name: {"inode": inode(b), "offset": 9},
                c.name: {"inode": inode(c) + 1, "offset": 10}, d.name: {"inode": inode(d), "offset": 10}}  # fmt: skip
    (results / "ship.state.json").write_text(json.dumps(progress))
    cleanup.cleanup(tmp_path, NOW, **free)
    assert files(results) == {
        b.name,
        c.name,
        d.name,
        "ship.state.json",
    }  # d 是最新的，trader 还在写


def test_cleanup_makes_room_oldest_first_and_says_when_it_cannot(tmp_path, capsys):
    old, mid, new = (put(tmp_path / f"record/v/{n}.rec", age) for n, age in (("old", 5), ("mid", 3), ("new", 0.01)))  # fmt: skip
    room = lambda _: cleanup.MIN_FREE + 20 - sum(p.stat().st_size for p in tmp_path.rglob("*.rec"))  # noqa: E731  # fmt: skip
    assert cleanup.cleanup(tmp_path, NOW, free=room) is None
    assert not old.exists() and mid.exists() and new.exists()
    why = cleanup.cleanup(tmp_path, NOW, free=lambda _: 0)
    assert not mid.exists() and new.exists() and "能删的都删了" in why  # 正在写的不动


def test_cleanup_gives_up_old_core_logs_too(tmp_path):
    """核心日志和录制长得一样快，策略输入日志每次启动又多一份。只删录制的话，录制删光了，盘还是会被它们写满。"""

    def boot(start: int, age: float) -> list[Path]:
        return [put(tmp_path / f"state/{x}", age, 75) for x in (f"core-{start}.rec", f"core-{start}.out", f"core-{start}.accounts.jsonl", f"inputs/3-0a-{start}.log")]  # fmt: skip

    first, second, running = boot(100, 9), boot(200, 0.01), boot(300, 0)
    record = put(tmp_path / "record/v/a.rec", 5, 100)
    kept = lambda: [p for p in (*first, record, *second, *running) if p.exists()]  # noqa: E731
    used = lambda: sum(p.stat().st_size for p in kept())  # noqa: E731
    # 差一点够：只删最旧的那次启动，几个文件一起
    assert cleanup.cleanup(tmp_path, NOW, free=lambda _: cleanup.MIN_FREE + 750 - used()) is None
    assert kept() == [record, *second, *running]
    why = cleanup.cleanup(tmp_path, NOW, free=lambda _: 0)
    assert kept() == running and "重启 quant-trader" in why


def test_cleanup_knows_the_names_the_real_trader_uses(tmp_path):
    """文件名是 trader 起的。它改了名、清理没跟上，不会报错，只是再也不删，一直攒到盘满。"""
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path) as t:
        t.deploy(3)
        t.start().recovered()
        t.stop()
        t.start().recovered()
        cleanup.cleanup(tmp_path, time.time(), free=lambda _: 0)
    state = tmp_path / "state"  # 只剩最后一次启动的：核心日志三个文件，3 号策略的输入日志一个
    left = [*state.glob("core-*"), *(state / "inputs").iterdir()]
    assert sorted(p.name.split("-")[0] for p in left) == ["3", "core", "core", "core"]


# ---- 事件 ----


def test_events_counts_only_the_last_ten_minutes(tmp_path):
    def event(kind, ago, scope="all"):
        return json.dumps({"t": "event", "kind": kind, "scope": scope, "ts_ns": (NOW - ago) * 10**9, "boot": 1, "seq": 1, "detail": {}})  # fmt: skip

    rows = [event("restart", 700), event("strategy_trapped", 500, "strategy:3"), event("strategy_trapped", 5, "strategy:3"),
            json.dumps({"t": "equity", "ts_ns": NOW * 10**9}), event("stop", 1)]  # fmt: skip
    path = tmp_path / "1-000001.jsonl"
    path.write_text("\n".join(rows) + '\n{"t": "eve')  # 最后一行正写到一半
    os.utime(path, (NOW, NOW))
    old = tmp_path / "0-000001.jsonl"
    old.write_text("坏的，但是早就不写了\n")
    os.utime(old, (NOW - 3600,) * 2)
    seen = events.recent(tmp_path, NOW)
    assert dict(seen) == {("strategy_trapped", "strategy:3"): 2, ("stop", "all"): 1}


# ---- 实盘必须有守护进程 ----


@pytest.mark.parametrize(
    "trader, guard, ok, said",
    [
        ([(101, "paper")], None, True, ""),
        ([(101, "paper")], [101], True, "yes\n"),
        ([(101, "live"), (102, "paper")], [101], True, "yes\n"),
        ([(101, "live")], None, False, ""),
        ([(101, "live"), (102, "live")], [101], False, ""),
    ],
)
def test_live_accounts_must_be_guarded(tmp_path, trader, guard, ok, said):
    (tmp_path / "trader.json").write_text(json.dumps({"accounts": [{"account_id": i, "mode": m} for i, m in trader]}))  # fmt: skip
    if guard is not None:
        (tmp_path / "guard.json").write_text(json.dumps({"accounts": [{"account_id": i} for i in guard]}))  # fmt: skip
    r = subprocess.run(["python3", HERE / "guarded.py", tmp_path], capture_output=True, text=True)
    assert (r.returncode == 0) == ok and r.stdout == said


OTHER = "0x" + "Ab" * 20
MISMATCHES = {
    "nothing": lambda t, g: None,  # 两份样例自己要对得上
    "case": lambda t, g: (t["accounts"][1]["gateway"].update(master=OTHER.lower()), g["accounts"][1]["gateway"].update(master=OTHER)),
    "venue": lambda t, g: g["accounts"][0].update(venue="hyperliquid"),
    "network": lambda t, g: g["accounts"][1]["options"].update(network="testnet"),
    "master": lambda t, g: g["accounts"][1]["gateway"].update(master=OTHER),
    "sub_account": lambda t, g: t["accounts"][1]["gateway"].update(sub_account=OTHER),
    "sub_account的另一边": lambda t, g: g["accounts"][1]["gateway"].update(sub_account=OTHER),
    "trader_port": lambda t, g: g.update(trader_port=8087),
}  # fmt: skip


@pytest.mark.parametrize("what", MISMATCHES, ids=[f"case{i}" for i in range(len(MISMATCHES))])
def test_the_guard_must_watch_the_very_same_account(tmp_path, what):
    """账户号一样，看的却是另一个账户：守护进程不会报错，只会一直看着一个空账户。"""
    trader, guard = (json.loads((REPO / f"config/{f}.example.json").read_text()) for f in ("trader.live", "guard"))  # fmt: skip
    MISMATCHES[what](trader, guard)
    (tmp_path / "trader.json").write_text(json.dumps(trader))
    (tmp_path / "guard.json").write_text(json.dumps(guard))
    r = subprocess.run(["python3", HERE / "guarded.py", tmp_path], capture_output=True, text=True)
    if what in ("nothing", "case"):
        assert (r.returncode, r.stdout) == (0, "yes\n"), r.stderr
    else:
        assert r.returncode == 1 and r.stdout == "" and what.removesuffix("的另一边") in r.stderr


# ---- 换完以后，账户真的接管了吗 ----


def test_ready_means_the_real_trader_has_taken_over(tmp_path):
    """真的 trader 重启一次。就绪通知在策略加载之前就发了，那时候指标页里一个账户都没有，不能当成「都好了」。"""
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    build = hashlib.sha256(TRADER.read_bytes()).hexdigest()
    with Trader(tmp_path) as t:
        config = json.loads((tmp_path / "trader.json").read_text())
        check = lambda: ready.trader(t.http("metrics"), config, build)  # noqa: E731
        t.deploy(3)
        t.deploy(4, 102)
        t.start().recovered()
        t.stop()
        t.start()
        until("都接管完", lambda: not check(), 30)
        # 不能写成一定在「等第一个目标」：起来以后刚好跨过一个整分钟，策略就已经给了
        phase = {a["account_id"]: a["phase"] for a in t.state()["accounts"]}
        assert phase.keys() == {101, 102} and "reconciling" not in phase.values()
        assert "不是刚换上的" in ready.trader(t.http("metrics"), config, "别的程序")
        # 名单里有、它却没有接的
        path = tmp_path / "state/loaded.json"
        path.write_text(json.dumps([*json.loads(path.read_text()), {"account_id": 103}]))
        assert "[103]" in check()


def test_ready_reads_the_page_account_by_account(tmp_path):
    config = {"state_dir": str(tmp_path)}

    def page(age: str = "0.004", **phase: str) -> str:
        rows = [f'quant_trader_phase{{account="{a[1:]}",strategy="3"}} {p}\n' for a, p in phase.items()]  # fmt: skip
        return f'quant_trader_info{{build="b"}} 1\nquant_trader_heartbeat_age_seconds{{thread="core"}} 0.001\nquant_trader_heartbeat_age_seconds{{thread="strategy"}} {age}\n{"".join(rows)}'  # fmt: skip

    assert ready.trader(page(), config, "b") == ""  # 第一次部署，还没有策略
    assert "没转起来" in ready.trader(page(age="3.100"), config, "b")  # 还在编译策略
    (tmp_path / "loaded.json").write_text('[{"account_id": 101}, {"account_id": 102}]')
    assert "[101, 102]" in ready.trader(page(), config, "b")
    assert "[102] 还没有出现" in ready.trader(page(a101="1"), config, "b")
    assert "[102] 还没有接管完" in ready.trader(page(a101="2", a102="0"), config, "b")
    assert ready.trader(page(a101="2", a102="1"), config, "b") == ""


def test_ready_wants_the_guard_to_have_seen_every_account():
    config = {"accounts": [{"account_id": 101}, {"account_id": 201}]}
    ok, equity = 'quant_guard_account_ok{account="%s"} %s\n', 'quant_guard_equity{account="%s"} 9000.5\n'  # fmt: skip
    fresh = ok % (101, 1) + ok % (201, 1)  # 刚启动，一次都还没查完，account_ok 就是 1
    assert "[101, 201]" in ready.guard(fresh, config)
    assert "[201]" in ready.guard(fresh + equity % 101, config)
    assert ready.guard(fresh + equity % 101 + equity % 201, config) == ""
    assert "[201]" in ready.guard(ok % (101, 1) + ok % (201, 0) + equity % 101 + equity % 201, config)  # fmt: skip
    empty = (equity % 201).replace("9000.5", "0.00000000")  # 看的是一个空账户
    assert "[201]" in ready.guard(fresh + equity % 101 + empty, config)


# ---- deploy.sh 和 activate.sh：假的 ssh 在一个临时目录里真的执行那些命令 ----

FAKES = {
    # 远端的 /opt、/etc、/var 都换成临时目录下的。传上去的激活脚本也照样换，顺便把等两分钟改短
    "ssh": r"""
shift # --
cmd=$(sed -E "s#/(opt|etc|var/lib|var/log)/#$ROOT/\1/#g" <<< "$2")
bash -c "$cmd" || exit
for f in "$ROOT"/opt/quant/releases/*/app/deploy/trader/activate.sh; do
    grep -q "$ROOT" "$f" || { sed -E "s#/(opt|etc|var/lib|var/log)/#$ROOT/\1/#g; s/wait_ready 5 120/wait_ready 5 8/; s/wait_ready 1 60/wait_ready 1 3/" "$f" > "$f.x"; cat "$f.x" > "$f"; rm "$f.x"; }
done""",
    "gh": """
case "$2" in
    list) [[ "$*" = *"--event push "* ]] && echo "77 $BUILT"; [[ "$*" != *"--event workflow_dispatch "* || -z "$MANUAL" ]] || echo "$MANUAL $BUILT" ;;
    download) [ "$3" -gt "${EXPIRED:-0}" ] || exit 1; for p in trader risk_guard; do printf '#!/bin/bash\\necho "%s $*" >> $LOG\\n[ "$CHECK" != %s ]\\n# %s\\n' $p $p "$RANDOM" > "${!#}/$p"; done ;;
esac""",
    "uv": "printf 'numpy==2 \\\\\\n    --hash=sha256:a\\npsycopg==3.3.10 \\\\\\n    --hash=sha256:b\\npsycopg-binary==3.3.10 ; x \\\\\\n    --hash=sha256:c\\nwebsockets==1\\n'",
    # python3 -m venv 不真的建
    "python3": """
[ "$1 $2" = "-m venv" ] || exec "$REAL_PYTHON" "$@"
mkdir -p "$3/bin"; printf '#!/bin/bash\\necho "pip $*" >> $LOG\\n' > "$3/bin/python"; chmod 755 "$3/bin/python" """,
    "runuser": 'shift 3; "$@"',
    "stat": """
case "${!#}" in *db_tunnel_key) echo "quant-trader ${MODE:-600}" ;; */secrets/*) echo "quant-guard 600" ;; *) echo "root 600" ;; esac""",
    "sha256sum": 'shasum -a 256 "$@"',
    "mv": 'if [ "$1" = -fT ]; then rm -f "$3"; /bin/mv "$2" "$3"; else /bin/mv "$@"; fi',
    # 照 systemd 的规矩：手里拿的是上次 daemon-reload 时的单元，光改文件不算数；进程跑的是重启那一刻的程序。
    # 坏法只在 current 指着新版本时起作用：FAIL 是哪条命令失败，STUCK 是哪个单元说重启了、其实还是原来的进程
    "systemctl": r"""
now=$(basename "$(readlink "$ROOT/opt/quant/current")")
echo "  current=$now" >> $LOG
[ "$now" != "$NEW" ] || [ "$*" != "$FAIL" ] || exit 1
unit=${!#}
case "$*" in
    daemon-reload) rm -rf "$ROOT/loaded"; cp -R "$ROOT/etc/systemd/system" "$ROOT/loaded" ;;
    "restart quant-trader" | "restart quant-guard")
        ! grep -q ^BadOption "$ROOT/loaded/$unit.service" || exit 1
        [ "$now" != "$NEW" ] || [ "$unit" != "$STUCK" ] || exit 0
        shasum -a 256 "$ROOT/opt/quant/current/bin/trader" | cut -d" " -f1 > "$ROOT/running-$unit" ;;
esac""",
    # 正在跑的那两个进程的指标页。PHASE、GUARD 是新版本的 101 号账户在里面是什么样，空的就是没有这一行。
    # 头 EARLY 次问的时候策略还没加载完，也没有这一行
    "curl": r"""
now=$(basename "$(readlink "$ROOT/opt/quant/current")")
[ "$now" = "$NEW" ] || { PHASE='} 1'; GUARD=ok,seen; }
case "${!#}" in
    *8088*)
        echo "quant_trader_info{build=\"$(cat "$ROOT/running-quant-trader")\"} 1"
        echo 'quant_trader_heartbeat_age_seconds{thread="strategy"} 0.004'
        echo x >> "$ROOT/asked"
        [ -z "$PHASE" ] || [ "$(wc -l < "$ROOT/asked")" -le "$EARLY" ] || echo "quant_trader_phase{account=\"101\"$PHASE" ;;
    *8089*)
        [[ $GUARD = *ok* ]] && echo 'quant_guard_account_ok{account="101"} 1' || echo 'quant_guard_account_ok{account="101"} 0'
        [[ $GUARD != *seen* ]] || echo 'quant_guard_equity{account="101"} 9000.5' ;;
esac""",
    "flock": '[ -z "$LOCKED" ]',
    # HOLD 指着的文件在，就停在这里等
    "sleep": 'while [ -e "$HOLD" ]; do touch "$HOLD.seen"; /bin/sleep 0.02; done',
}  # fmt: skip
NOOP = "prometheus promtool grafana-server chronyc ufw chown"


@pytest.fixture
def machine(tmp_path, monkeypatch):
    repo, bin_, log, root = (tmp_path / d for d in ("repo", "bin", "log", "root"))
    shutil.copytree(REPO / "deploy", repo / "deploy", ignore=shutil.ignore_patterns("__pycache__"))
    for d in ("research", "docs", "libs"):
        (repo / d).mkdir()
        (repo / d / "x").touch()
    git = ["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null"]  # fmt: skip
    subprocess.run([*git, "init", "-q"], check=True)
    for d in ("opt/quant/releases", "etc/quant/secrets", "etc/systemd/system", "etc/prometheus", "etc/grafana", "var/lib/quant/state", "var/log"):  # fmt: skip
        (root / d).mkdir(parents=True)
    etc = root / "etc/quant"
    for f in ("db_tunnel.conf", "db_tunnel_known_hosts", "db_tunnel_key", "sync.env", "grafana.env", "secrets/guard.json"):  # fmt: skip
        (etc / f).write_text("A=1\n")
    state = root / "var/lib/quant/state"
    trader = {"state_dir": str(state), "accounts": [{"account_id": 101, "mode": "live"}]}
    (etc / "trader.json").write_text(json.dumps(trader))
    (state / "loaded.json").write_text('[{"account_id": 101}]')
    (etc / "guard.json").write_text('{"accounts": [{"account_id": 101}]}')
    bin_.mkdir()
    for name, body in (FAKES | dict.fromkeys(NOOP.split(), "")).items():
        (bin_ / name).write_text(f'#!/bin/bash\necho "{name} $*" >> $LOG\n{body}\n')
        (bin_ / name).chmod(0o755)
    for k, v in {"PATH": f"{bin_}:/usr/bin:/bin", "LOG": log, "ROOT": root, "REAL_PYTHON": shutil.which("python3")}.items():  # fmt: skip
        monkeypatch.setenv(k, str(v))

    class Machine:
        etc = root / "etc"
        opt = root / "opt/quant"

        log = root / "var/log/quant-activate.log"

        def commit(self, path="docs/x", add="") -> str:
            """改一个文件，提交。add 是加在末尾的一行，不写就整个换掉。"""
            old = (repo / path).read_text() if add else ""
            (repo / path).write_text(old + (add and add + "\n" or os.urandom(8).hex()))
            subprocess.run([*git, "add", "."], check=True)
            subprocess.run([*git, "commit", "-qm", "x"], check=True)
            self.head = subprocess.run([*git, "rev-parse", "HEAD"], check=True, capture_output=True, text=True).stdout.strip()  # fmt: skip
            return self.head

        def env(self, **more) -> dict[str, str]:
            return os.environ | {"BUILT": self.built, "NEW": self.head, "FAIL": "没有", "STUCK": "", "PHASE": "} 1", "GUARD": "ok,seen", "EARLY": "0", "HOLD": "", "LOCKED": ""} | more  # fmt: skip

        def units(self, where="etc/systemd/system") -> dict[str, str]:
            return {str(p.relative_to(root / where)): p.read_text() for p in (root / where).rglob("*") if p.is_file()}  # fmt: skip

        def deploy(self, *args, **env) -> tuple[subprocess.CompletedProcess, str]:
            log.write_text("")
            env = self.env(**env)
            r = subprocess.run(["bash", repo / "deploy/trader/deploy.sh", "trade", *args], cwd=repo, env=env, capture_output=True, text=True)  # fmt: skip
            return r, log.read_text().replace(str(root), "")

        def link(self, name: str) -> str:
            p = self.opt / name
            return p.readlink().name if p.is_symlink() else ""

    m = Machine()
    m.repo = repo
    m.built = m.commit("libs/x")
    return m


def test_first_deploy(machine):
    r, log = machine.deploy()
    assert r.returncode == 0, r.stderr
    assert machine.link("current") == machine.head and machine.link("previous") == ""
    release = machine.opt / "releases" / machine.head
    need = (release / "requirements.txt").read_text()
    assert "psycopg==" in need and "psycopg-binary==" in need and "numpy" not in need and "websockets" not in need and need.count("--hash") == 2  # fmt: skip
    assert "--require-hashes" in log and (release / "app/research/x").exists() and not (release / "app/docs").exists()  # fmt: skip
    installed = {p.name for p in (machine.etc / "systemd/system").glob("quant-*")}
    assert installed == {p.name for p in SYSTEMD.glob("quant-*")}
    # 没有 [Install] 的由定时器拉起；别的每一个都要有人去启用
    for p in SYSTEMD.glob("quant-*"):
        if "[Install]" in p.read_text():
            assert re.search(rf"systemctl enable .*{p.stem if p.suffix == '.service' else p.name}", log), p.name  # fmt: skip
    assert log.index("trader --config /etc/quant/trader.json --check") < log.index("systemctl restart quant-guard") < log.index("systemctl restart quant-trader")  # fmt: skip
    assert "8089" in (machine.etc / "prometheus/quant-guard.json").read_text()
    assert (machine.etc / "grafana/quant/dashboards/trader.json").exists()


def test_a_page_without_accounts_is_not_success(machine):
    """第一次部署没有名单可以点。头几秒一个账户都没有，这不算接管完：等它们出现，再等它们接管。"""
    [loaded] = (machine.etc.parent / "var/lib/quant/state").glob("loaded.json")
    loaded.unlink()
    r, _ = machine.deploy(EARLY="3", PHASE="} 0")
    assert r.returncode == 1 and "[101] 还没有接管完" in r.stderr and "没有别的版本" in r.stderr


def test_deploy_again_then_roll_back(machine):
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    second = machine.commit()  # 只改了文档，C++ 没变，还用上次的产物
    r, _ = machine.deploy()
    assert r.returncode == 0, r.stderr
    assert (machine.link("current"), machine.link("previous")) == (second, first)
    r, log = machine.deploy("--rollback")
    assert r.returncode == 0, r.stderr
    assert (machine.link("current"), machine.link("previous")) == (first, second)
    assert "--check" in log and log.index("restart quant-guard") < log.index("restart quant-trader")
    machine.commit()
    assert machine.deploy()[0].returncode == 0
    assert {p.name for p in (machine.opt / "releases").iterdir()} == {
        machine.head,
        first,
    }  # 只留两版


BAD = {
    "trader 起不来": {"FAIL": "restart quant-trader"},
    "守护进程起不来": {"FAIL": "restart quant-guard"},
    "守护进程查不到账户": {"GUARD": "seen"},
    "守护进程一次都没查成": {"GUARD": "ok"},
    "一直接管不完": {"PHASE": "} 0"},
    "账户没有出现": {"PHASE": ""},
    "还是原来的进程": {"STUCK": "quant-trader"},
    "没料到的一步失败": {"FAIL": "enable -q quant-trader"},
}


@pytest.mark.parametrize("env", BAD.values(), ids=[f"case{i}" for i in range(len(BAD))])
def test_a_bad_version_goes_back_by_itself(machine, env):
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    units = machine.units()
    machine.commit("deploy/trader/systemd/quant-trader.service", "# 新版")
    machine.commit("deploy/trader/systemd/prometheus.conf", "# 新版")
    r, log = machine.deploy(**env)
    assert r.returncode == 1 and "已经退回" in r.stderr and "旧的" not in r.stderr
    assert machine.link("current") == first and machine.link("previous") == ""
    # 程序和单元都换回去了，而且 systemd 重新读过；两个进程都是在换回去以后重启的
    assert machine.units() == machine.units("loaded") == units
    reloaded = log.rindex("systemctl daemon-reload")
    for name in ("quant-guard", "quant-trader"):
        assert f"current={first}" in log[log.index(f"systemctl restart {name}", reloaded) :]
    if env in (BAD["守护进程起不来"], BAD["守护进程查不到账户"], BAD["守护进程一次都没查成"]):
        # 守护进程没过，新的 trader 一次都没起来过
        assert log.count("systemctl restart quant-trader") == 1


def test_a_broken_unit_file_goes_back_too(machine):
    """起不来的原因就在新单元里。只换回程序，旧的 trader 也起不来，持仓就没人管了。"""
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    machine.commit("deploy/trader/systemd/quant-trader.service", "BadOption=1")
    r, _ = machine.deploy()
    assert r.returncode == 1 and "已经退回" in r.stderr and "旧的" not in r.stderr
    assert machine.link("current") == first


@pytest.mark.parametrize("good", [False, True])
def test_losing_the_connection_does_not_leave_it_half_done(machine, tmp_path, good):
    """换到一半 SSH 断了，输出写不出去了。新版不行还是要退回，行就要把监控也装完。"""
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    machine.commit()
    assert machine.deploy(FAIL="restart quant-guard")[0].returncode == 1  # 只为了把新版传上去
    hold = tmp_path / "hold"
    hold.touch()
    p = subprocess.Popen(["bash", machine.opt / "releases" / machine.head / "app/deploy/trader/activate.sh"],
                         env=machine.env(PHASE="} 1" if good else "} 0", HOLD=str(hold)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)  # fmt: skip
    until("在等接管", (tmp_path / "hold.seen").exists, 30)
    p.stdout.close()
    (tmp_path / "log").write_text("")
    hold.unlink()
    assert p.wait(timeout=60) == (0 if good else 1)
    assert machine.link("current") == (machine.head if good else first)
    assert ("换好了：" if good else "已经退回") in machine.log.read_text().splitlines()[-1]
    assert ("restart prometheus" in (tmp_path / "log").read_text()) == good


def test_two_deploys_do_not_mix(machine):
    r, log = machine.deploy(LOCKED="1")
    assert r.returncode == 1 and "上一次还没换完" in r.stderr
    assert machine.link("current") == "" and "systemctl" not in log


def test_monitoring_that_does_not_start_is_said_out_loud(machine):
    assert machine.deploy()[0].returncode == 0
    machine.commit()
    r, _ = machine.deploy(FAIL="restart prometheus prometheus-node-exporter grafana-server")
    assert r.returncode == 1 and "程序换好了" in r.stderr and "没装完" in r.stderr
    assert machine.link("current") == machine.head  # 交易是好的，不为了看板退回去


def test_a_failed_check_changes_nothing(machine):
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    machine.commit()
    cases = [
        ({"CHECK": "trader"}, "trader --check 没过"),
        ({"CHECK": "risk_guard"}, "risk_guard --check 没过"),
        ({"MODE": "644"}, "权限 600"),
    ]
    for env, why in cases:
        r, log = machine.deploy(**env)
        assert r.returncode == 1 and why in r.stderr
        assert machine.link("current") == first and "systemctl" not in log
    for path, body, why in (
        ("sync.env", "URL=<密码>\n", "没填"),
        ("guard.json", '{"accounts": [{"account_id": 9}]}', "[101]"),
    ):
        old = (machine.etc / "quant" / path).read_text()
        (machine.etc / "quant" / path).write_text(body)
        r, log = machine.deploy()
        assert r.returncode == 1 and why in r.stderr
        assert machine.link("current") == first and "systemctl" not in log
        (machine.etc / "quant" / path).write_text(old)


def test_paper_only_runs_without_a_guard(machine):
    (machine.etc / "quant/guard.json").unlink()
    config = machine.etc / "quant/trader.json"
    config.write_text(config.read_text().replace("live", "paper"))
    r, log = machine.deploy()
    assert r.returncode == 0, r.stderr
    assert "restart quant-guard" not in log and "risk_guard" not in log
    assert (machine.etc / "prometheus/quant-guard.json").read_text() == "[]\n"


def test_deploy_only_ships_what_ci_built(machine):
    (machine.repo / "docs/x").write_text("没提交")
    r, log = machine.deploy()
    assert r.returncode == 1 and "先提交" in r.stderr and log == ""
    machine.commit("libs/x")  # C++ 改了，流水线编的还是上一个提交
    r, log = machine.deploy()
    assert r.returncode == 1 and "没有找到" in r.stderr
    assert "gh run download" not in log and machine.link("current") == ""


def test_expired_binaries_can_be_rebuilt_by_hand(machine):
    """C++ 90 天没改，那次推送编的产物就没了。手动重跑一次，取新的那份。"""
    r, log = machine.deploy(EXPIRED="77")
    assert r.returncode == 1 and "gh workflow run cpp.yml --ref main" in r.stderr
    assert "ssh -- trade" in log and machine.link("current") == ""
    r, log = machine.deploy(EXPIRED="77", MANUAL="1234")
    assert r.returncode == 0, r.stderr
    assert "gh run download 1234 " in log and machine.link("current") == machine.head


@pytest.mark.parametrize("args", [[], ["-oProxyCommand=x"], ["a b"], ["trade", "--force"]])
def test_deploy_refuses_odd_arguments(machine, args):
    r = subprocess.run(["bash", HERE / "deploy.sh", *args], capture_output=True, text=True)
    assert r.returncode == 1 and "没有部署" in r.stderr

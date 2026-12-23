"""交易机的脚本和单元里，本机能查的部分。真的装上去要在交易机上验，见 docs/notes/trade-host.md 的检查单。"""

import json
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from deploy.trader import cleanup, events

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
    assert u["User"] in (["quant-trader"], ["quant-guard"])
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
        assert (REPO / script).exists() and u["PrivateNetwork"] == ["yes"]


def test_events_file_is_where_node_exporter_looks():
    out = unit(SYSTEMD / "quant-events.service")["ExecStart"][0].split()[-1]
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
    # 清理要赶在 trader 自己停录制之前动手
    assert cleanup.MIN_FREE > c["min_free_gb"] * 2**30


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
        put(tmp_path / "state/inputs/3-new.log", 1),
        # 第二旧的一次启动：有一个文件还新，三个都留
        put(tmp_path / "state/core-200.rec", 40), put(tmp_path / "state/core-200.out", 5),
        # 最后一次启动，跑了一年
        put(tmp_path / "state/core-1000.rec", 365), put(tmp_path / "state/core-1000.out", 365),
    ]  # fmt: skip
    gone = [
        put(tmp_path / "record/binance_um/market-old.rec", 15), put(tmp_path / "state/inputs/3-old.log", 31),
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


# ---- deploy.sh 和 activate.sh：假的 ssh 在一个临时目录里真的执行那些命令 ----

FAKES = {
    # 远端的 /opt、/etc、/var/lib 都换成临时目录下的。传上去的激活脚本也照样换
    "ssh": r"""
shift # --
cmd=$(sed -E "s#/(opt|etc|var/lib)/#$ROOT/\1/#g" <<< "$2")
bash -c "$cmd" || exit
for f in "$ROOT"/opt/quant/releases/*/app/deploy/trader/activate.sh; do
    grep -q "$ROOT" "$f" || { sed -E "s#/(opt|etc|var/lib)/#$ROOT/\1/#g" "$f" > "$f.x"; cat "$f.x" > "$f"; rm "$f.x"; }
done""",
    "gh": """
case "$2" in
    list) echo "77 $BUILT" ;;
    download) for p in trader risk_guard; do printf '#!/bin/bash\\necho "%s $*" >> $LOG\\n[ "$CHECK" != %s ]\\n# %s\\n' $p $p "$RANDOM" > "${!#}/$p"; done ;;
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
    # 新版本起不来：BAD 里写单元名，只在 current 指着新版本时失败
    "systemctl": """
echo "  current=$(basename "$(readlink "$ROOT/opt/quant/current")")" >> $LOG
[ "$1 $2" != "restart $BAD" ] || [ "$(basename "$(readlink "$ROOT/opt/quant/current")")" != "$NEW" ]""",
    "curl": """
case "${!#}" in
    *8088*) echo "quant_trader_info{build=\\"$(shasum -a 256 "$ROOT/opt/quant/current/bin/trader" | cut -d' ' -f1)\\"} 1"; echo 'quant_trader_phase{account="101"} 1' ;;
    *8089*) echo "quant_guard_account_ok{account=\\"101\\"} ${GUARD_OK:-1}" ;;
esac""",
}  # fmt: skip
NOOP = "prometheus promtool grafana-server chronyc ufw chown sleep"


@pytest.fixture
def machine(tmp_path, monkeypatch):
    repo, bin_, log, root = (tmp_path / d for d in ("repo", "bin", "log", "root"))
    shutil.copytree(REPO / "deploy", repo / "deploy", ignore=shutil.ignore_patterns("__pycache__"))
    for d in ("research", "docs", "libs"):
        (repo / d).mkdir()
        (repo / d / "x").touch()
    git = ["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null"]  # fmt: skip
    subprocess.run([*git, "init", "-q"], check=True)
    for d in ("opt/quant/releases", "etc/quant/secrets", "etc/systemd/system", "etc/prometheus", "etc/grafana", "var/lib"):  # fmt: skip
        (root / d).mkdir(parents=True)
    etc = root / "etc/quant"
    for f in ("db_tunnel.conf", "db_tunnel_known_hosts", "db_tunnel_key", "sync.env", "grafana.env", "secrets/guard.json"):  # fmt: skip
        (etc / f).write_text("A=1\n")
    (etc / "trader.json").write_text('{"accounts": [{"account_id": 101, "mode": "live"}]}')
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

        def commit(self, path="docs/x") -> str:
            (repo / path).write_text(os.urandom(8).hex())
            subprocess.run([*git, "add", "."], check=True)
            subprocess.run([*git, "commit", "-qm", "x"], check=True)
            self.head = subprocess.run([*git, "rev-parse", "HEAD"], check=True, capture_output=True, text=True).stdout.strip()  # fmt: skip
            return self.head

        def deploy(self, *args, **env) -> tuple[subprocess.CompletedProcess, str]:
            log.write_text("")
            env = os.environ | {"BUILT": self.built, "NEW": self.head, "BAD": "没有"} | env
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


@pytest.mark.parametrize("env", [{"BAD": "quant-trader"}, {"BAD": "quant-guard"}, {"GUARD_OK": "0"}])  # fmt: skip
def test_a_bad_version_goes_back_by_itself(machine, env):
    first = machine.head
    assert machine.deploy()[0].returncode == 0
    machine.commit()
    r, log = machine.deploy(**env)
    assert r.returncode == 1 and "已经退回" in r.stderr
    assert machine.link("current") == first and machine.link("previous") == ""
    # 最后一次重启的时候已经指回旧版了
    last = log[log.rindex("systemctl restart quant-trader") :]
    assert f"current={first}" in last
    if env != {"BAD": "quant-trader"}:  # 守护进程没过，新的 trader 一次都没起来过
        assert log.count("systemctl restart quant-trader") == 1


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
    (machine.etc / "quant/trader.json").write_text('{"accounts": [{"account_id": 101, "mode": "paper"}]}')  # fmt: skip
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


@pytest.mark.parametrize("args", [[], ["-oProxyCommand=x"], ["a b"], ["trade", "--force"]])
def test_deploy_refuses_odd_arguments(machine, args):
    r = subprocess.run(["bash", HERE / "deploy.sh", *args], capture_output=True, text=True)
    assert r.returncode == 1 and "没有部署" in r.stderr

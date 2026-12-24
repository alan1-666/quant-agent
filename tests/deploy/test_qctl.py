"""qctl.sh 对着真的 trader（假行情）跑一遍。守护进程和 SSH 用本机的假的代替。"""

import json
import os
import pty
import re
import shutil
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

import pytest

from deploy.trader.drill import TRADER, Trader, until

QCTL = Path(__file__).parents[2] / "deploy/qctl.sh"
ACCOUNT = {"account_id": 101, "venue": "binance_um", "ok": True, "error": "", "last_ok_age_seconds": 2, "check_error": "", "equity": "9000.5",
           "day_start": "10000", "day": 1, "day_loss_ratio": "0.09500000", "tripped": True, "reason": "当日亏损", "tripped_ns": 1,
           "price_band": "0.005", "positions": [{"symbol": "BTCUSDT", "qty": "0.1", "notional": "9000"}]}  # fmt: skip


@pytest.fixture
def guard():
    """照 risk_guard 的 /state 格式答话，记下收到的命令。"""

    class Handler(BaseHTTPRequestHandler):
        def answer(self, code: int, body: dict):
            self.send_response(code)
            self.end_headers()
            self.wfile.write((json.dumps(body, ensure_ascii=False) + "\n").encode())

        def do_GET(self):
            # circuits 是给冒充 trader 的那两条测试的，真的守护进程没有
            self.answer(200, {"start_ns": 0, "now_ns": 36 * 10**11, "state_save_failing": False, "accounts": [ACCOUNT], "circuits": server.circuits()})  # fmt: skip

        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"])).decode()
            server.asked = time.monotonic()
            server.got.append((self.path, self.headers["Content-Type"], body))
            ok = "999" not in body
            self.answer(200 if ok else 400, {"ok": True} if ok else {"error": "没有这个账户"})

        def log_message(self, *_):
            pass

    server = HTTPServer(("127.0.0.1", 0), Handler)
    server.got, server.circuits = [], lambda: []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    yield server
    server.shutdown()
    server.server_close()


@pytest.fixture(scope="module")
def trader(tmp_path_factory):
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path_factory.mktemp("trader")) as t:
        t.deploy(3)
        t.start()
        t.recovered()
        yield t


@pytest.fixture
def qctl(guard, tmp_path, monkeypatch):
    (tmp_path / "reset_token").write_text("0xc0de\n")
    monkeypatch.setenv("QCTL_RESET_TOKEN", str(tmp_path / "reset_token"))
    env = os.environ | {"QCTL_GUARD_PORT": str(guard.server_port), "QCTL_TRADER_PORT": "1"}

    def run(*args: str, **more: str):
        return subprocess.run([QCTL, *args], env=env | more, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)  # fmt: skip

    return run


def test_every_command_reaches_the_real_trader(qctl, trader):
    def state() -> tuple[str, bool]:
        a = trader.account()
        return a["state"], a["disabled"]

    port = {"QCTL_TRADER_PORT": str(trader.port)}
    # 刚接管完还在等第一个目标，所以放开以后是只许减仓，不是正常
    free = ("reduce_only", "active")
    for cmd, scope, want in (
        ("halt", "all", ("halted", False)),
        ("resume", "all", None),
        ("reduce-only", "venue:binance_um", ("reduce_only", False)),
        ("resume", "venue:binance_um", None),
        ("flatten", "account:101", ("flatten", False)),
        ("resume", "account:101", None),
        ("disable", "strategy:3", ("flatten", True)),
        ("enable", "strategy:3", None),
    ):
        r = qctl(cmd, "--scope", scope, "--yes", **port)
        assert r.returncode == 0, r.stderr
        until(f"{cmd} 生效", lambda: state() == want if want else state()[0] in free and not state()[1], 10)  # noqa: B023  # fmt: skip


def test_resume_says_what_is_still_locked(qctl, trader):
    """守护进程触发时锁的是账户，亏过头锁的是策略。resume 只放开写明的那一级，放错了级不能说「已执行」就完了。"""
    port = {"QCTL_TRADER_PORT": str(trader.port)}
    trader.cmd("halt", "account:101")
    trader.cmd("reduce-only", "strategy:3")
    until("两级都锁住", lambda: len([c for c in trader.state()["circuits"] if c["latched"] != "active"]) == 2, 10)  # fmt: skip
    for scope, left in (("all", {"account:101", "strategy:3"}), ("strategy:3", {"account:101"}), ("account:101", set())):  # fmt: skip
        r = qctl("resume", "--scope", scope, "--yes", **port)
        assert set(re.findall(r"--scope (\S+)", r.stderr)) == left
        assert r.returncode == (1 if left else 0), r.stderr
        assert (trader.account()["state"] == "halted") == bool(left)


def test_resume_that_locks_again_at_once_is_a_failure(qctl, tmp_path):
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path, {"max_funds": "100"}) as t:  # 账户里的钱一直超过上限，放开就又锁上
        t.deploy(3)
        t.start()
        until("锁住", lambda: any(c["reason"] == "wallet_funds" for c in t.state()["circuits"]), 30)
        r = qctl("resume", "--scope", "account:101", "--yes", QCTL_TRADER_PORT=str(t.port))
        assert r.returncode == 1 and "--scope account:101" in r.stderr and "wallet_funds" in r.stderr  # fmt: skip


def test_resume_waits_before_it_looks(qctl, guard, monkeypatch):
    """命令排着队，要过一会儿才又锁上。看得太早就会当成放开了。"""
    monkeypatch.setitem(ACCOUNT, "strategy_id", 3)
    lock = {"scope": "account:101", "latched": "halted", "reason": "manual"}
    guard.circuits = lambda: [lock] if time.monotonic() > guard.asked + 0.5 else []
    r = qctl("resume", "--scope", "account:101", "--yes", QCTL_TRADER_PORT=str(guard.server_port))
    assert r.returncode == 1 and "--scope account:101" in r.stderr


def test_resume_says_to_restart_when_the_positions_disagree(qctl, guard, monkeypatch):
    """守护进程平过仓以后，本地记的还是原来的持仓，光 resume 永远放不开。"""
    monkeypatch.setitem(ACCOUNT, "strategy_id", 3)
    for reason in ("reconcile_diff", "manual"):
        guard.circuits = lambda reason=reason: [{"scope": "account:101", "latched": "halted", "reason": reason}]  # fmt: skip
        r = qctl("resume", "--scope", "account:101", "--yes", QCTL_TRADER_PORT=str(guard.server_port))  # fmt: skip
        assert r.returncode == 1 and reason in r.stderr
        assert ("systemctl restart quant-trader" in r.stderr) == (reason == "reconcile_diff")


def test_a_refused_command_is_a_failure(qctl, trader, guard):
    r = qctl("halt", "--scope", "strategy:99", QCTL_TRADER_PORT=str(trader.port))
    assert r.returncode == 1 and "什么都没做" in r.stderr
    r = qctl("reset", "--scope", "account:999", "--yes")
    assert r.returncode == 1 and "没有这个账户" in r.stderr
    r = qctl("halt", "--scope", "all")  # 端口上没有东西
    assert r.returncode == 1 and "没有应答" in r.stderr


def test_guard_commands_go_to_the_guard(qctl, guard, tmp_path):
    curl = tmp_path / "curl"  # 照样执行，顺便记下参数：那是别的用户用 ps 看得到的
    curl.write_text(
        f'#!/bin/bash\necho "$*" >> {tmp_path}/args\nexec {shutil.which("curl")} "$@"\n'
    )
    curl.chmod(0o755)
    path = f"{tmp_path}:{os.environ['PATH']}"
    said = [qctl(cmd, "--scope", scope, "--yes", PATH=path) for cmd, scope in (("trip", "account:101"), ("reset", "all"))]  # fmt: skip
    assert [r.returncode for r in said] == [0, 0], said
    assert guard.got == [
        ("/cmd", "application/json", '{"cmd":"trip","scope":"account:101"}'),
        ("/cmd", "application/json", '{"cmd":"reset","scope":"all","token":"0xc0de"}'),
    ]
    assert "c0de" not in (tmp_path / "args").read_text() + "".join(r.stdout + r.stderr for r in said)  # fmt: skip


def test_reset_without_the_token_sends_nothing(qctl, guard, tmp_path):
    # 平时读的，就是守护进程写的那个文件
    state = json.loads((QCTL.parents[1] / "config/guard.example.json").read_text())["state_dir"]
    assert f"{state}/reset_token" in QCTL.read_text()
    assert '"/reset_token"' in (QCTL.parents[1] / "apps/risk_guard/guard.cpp").read_text()
    (tmp_path / "reset_token").unlink()
    r = qctl("reset", "--scope", "all", "--yes")
    assert r.returncode == 1 and "root" in r.stderr and guard.got == []


def test_status_is_readable_and_survives_one_side_being_down(qctl, trader):
    r = qctl("status", QCTL_TRADER_PORT=str(trader.port))
    assert r.returncode == 0, r.stderr
    for text in ("binance_um", "模拟", "BTCUSDT", "守护进程", "9.50%", "当日亏损", "BTCUSDT 0.1"):
        assert text in r.stdout, text
    r = qctl("status")  # trader 不在，守护进程那半照样要看得到
    assert r.returncode == 1 and "trader 没有应答" in r.stdout and "BTCUSDT 0.1" in r.stdout


@pytest.mark.parametrize("cmd", ["flatten", "disable", "resume", "trip", "reset"])
def test_dangerous_commands_ask_first(qctl, guard, cmd):
    scope = "strategy:3" if cmd == "disable" else "all"
    r = qctl(cmd, "--scope", scope)
    assert r.returncode == 1 and "--yes" in r.stderr and guard.got == []

    def answer(text: bytes) -> int:
        """在一个真的终端里回答。"""
        ours, theirs = pty.openpty()
        env = os.environ | {"QCTL_GUARD_PORT": str(guard.server_port), "QCTL_TRADER_PORT": str(guard.server_port)}  # fmt: skip
        p = subprocess.Popen([QCTL, cmd, "--scope", scope], stdin=theirs, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)  # fmt: skip
        os.write(ours, text + b"\n")
        code = p.wait(timeout=30)
        os.close(ours)
        os.close(theirs)
        return code

    assert answer(b"y") == 1 and guard.got == []  # 只认完整的 yes
    assert answer(b"yes") == 0 and len(guard.got) == 1


@pytest.mark.parametrize(
    "args",
    [
        [], ["halt"], ["halt", "--scope"], ["halt", "--scope", ""], ["stop", "--scope", "all"], ["halt", "flatten", "--scope", "all"],
        ["halt", "--scope", 'all","x":"'], ["halt", "--scope", "all\nall"], ["halt", "--scope", "account:1;reboot"],
        ["halt", "--scope", "$(reboot)"], ["halt", "--scope", "account:-1"], ["halt", "--scope", "account:007"], ["halt", "--scope", "venue:okx"],
        ["enable", "--scope", "all"], ["reset", "--scope", "strategy:3"], ["status", "--scope", "all"], ["--host", "-oProxyCommand=reboot", "status"],
        ["--host", "a b", "status"], ["--host", "", "--scope", "all"],
    ],
    ids=repr,
)  # fmt: skip
def test_bad_arguments_never_get_out(qctl, guard, tmp_path, args):
    (tmp_path / "ssh").write_text(f"#!/bin/bash\ntouch {tmp_path}/called\n")
    (tmp_path / "ssh").chmod(0o755)
    r = qctl(*args, PATH=f"{tmp_path}:{os.environ['PATH']}", QCTL_TRADER_PORT=str(guard.server_port))  # fmt: skip
    assert r.returncode == 2 and guard.got == [] and not (tmp_path / "called").exists()


def test_over_ssh_it_runs_the_same_script_there(qctl, guard, tmp_path):
    """假的 ssh 照真的那样做：把最后一个参数交给对面的 shell，标准输入接过去。"""
    (tmp_path / "ssh").write_text(f'#!/bin/bash\necho "$*" >> {tmp_path}/log\ncd /; exec bash -c "${{!#}}"\n')  # fmt: skip
    (tmp_path / "ssh").chmod(0o755)
    path = f"{tmp_path}:{os.environ['PATH']}"
    r = qctl("--host", "trade", "trip", "--scope", "account:101", PATH=path)
    assert (
        r.returncode == 1 and "--yes" in r.stderr and not (tmp_path / "log").exists()
    )  # 在本机就先问
    r = qctl("--host", "trade", "trip", "--scope", "account:101", "--yes", PATH=path)
    assert r.returncode == 0, r.stderr
    assert (tmp_path / "log").read_text() == "-- trade bash -s -- --yes trip --scope account:101\n"
    assert len(guard.got) == 1
    r = qctl("--host", "trade", "status", PATH=path)
    assert "BTCUSDT 0.1" in r.stdout and r.returncode == 1

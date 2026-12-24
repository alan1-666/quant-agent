"""钥匙和批准流程。回测用假的；签名用现场生成的钥匙。"""

import json
import os
import subprocess
import sys
from datetime import date

import numpy as np
import pytest
from cryptography.hazmat.primitives import serialization as ser
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

from research.approval import keys
from research.approval.approve import Refused, approve, differences, plain
from research.data import colfile
from research.mcp_server.server import DAY_NS, Config
from research.registry import store

NOW = 1_800_000_000_000_000_000
RESULT = {"metrics": {"total_return": 0.1, "sharpe": 1.5, "max_drawdown": -0.2}, "years": [{"period": "2025", "return": 0.1}],
          "range": {"first_ns": 1735689600 * 10**9, "last_ns": 1767225600 * 10**9}, "trading": {"risk_rejects": 0},
          "equity": {"initial": "10000.0"}}  # fmt: skip
PARAMS = {"from": "2025-01-01", "to": "2026-01-01", "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive"}  # fmt: skip
HOURS = np.arange("2024-01-01", "2026-06-01", dtype="datetime64[h]")


# ---- 钥匙


def test_key_file_is_encrypted_private_and_never_overwritten(tmp_path):
    path = tmp_path / "keys/approval.pem"
    public = keys.generate(path, "correct horse battery")
    assert path.stat().st_mode & 0o777 == 0o600
    assert b"ENCRYPTED PRIVATE KEY" in path.read_bytes()
    key = keys.load(path, "correct horse battery")
    assert keys.public_hex(key.public_key()) == public and len(public) == 64
    with pytest.raises(ValueError, match="口令不对"):
        keys.load(path, "wrong horse battery")
    with pytest.raises(FileExistsError):
        keys.generate(path, "correct horse battery")
    path.chmod(0o640)
    with pytest.raises(ValueError, match="权限 600"):
        keys.load(path, "correct horse battery")


def test_bad_key_choices_are_refused(tmp_path):
    with pytest.raises(ValueError, match="至少 12"):
        keys.generate(tmp_path / "k", "short")
    with pytest.raises(ValueError, match="仓库"):
        keys.generate(keys.REPO / "secrets/k.pem", "correct horse battery")
    naked = tmp_path / "naked.pem"
    naked.write_bytes(Ed25519PrivateKey.generate().private_bytes(
        ser.Encoding.PEM, ser.PrivateFormat.PKCS8, ser.NoEncryption()))  # fmt: skip
    naked.chmod(0o600)
    with pytest.raises(ValueError, match="没有用口令加密"):
        keys.load(naked, "correct horse battery")
    link = tmp_path / "link"
    link.symlink_to(naked)
    with pytest.raises(ValueError, match="普通文件"):
        keys.load(link, "correct horse battery")


def test_the_command_refuses_to_run_without_a_terminal():
    """别的程序（包括编程助手）不能用管道喂确认文字和口令。"""
    r = subprocess.run([sys.executable, "-m", "research.approval", "keygen"], input="x\nx\n", capture_output=True,
                       text=True, cwd=keys.REPO, env={**os.environ, "PYTHONPATH": str(keys.REPO)})  # fmt: skip
    assert r.returncode != 0 and "要在终端里" in r.stderr


# ---- 批准


class World:
    def __init__(self, conn, tmp_path, cid):
        self.conn, self.cid, self.local = conn, cid, RESULT
        self.key = Ed25519PrivateKey.generate()
        self.code, self.shown, self.answer = 0, [], None
        self.usd = np.full(len(HOURS), 10_000)  # 训练段每小时的权益，默认从没交易过
        self.ns = HOURS.astype("datetime64[ns]").astype("<i8")
        colfile.write_dataset(tmp_path / "binance_um/BTCUSDT/bars", {"open_time_ns": self.ns})
        (tmp_path / "r").write_text('{"instruments": []}')
        self.cfg = Config(database_url="", lockbox_start=date(2026, 6, 1), data_dir=tmp_path, refdata=tmp_path / "r", run_backtest=self.run)  # fmt: skip

    def run(self, cfg, wasm, params, out):
        assert wasm.read_bytes() == store.wasm(self.conn, self.cid)
        (out / "result.json").write_text(json.dumps(self.local))
        colfile.write_dataset(out / "equity", {"time_ns": self.ns, "equity": self.usd * 10**8})
        colfile.write_dataset(out / "fills", {"instrument_id": np.array([], dtype="<i8")})
        return self.code, "策略 panic"

    def ask(self, prompt):
        """默认照抄屏幕上要求的那句。"""
        return prompt.splitlines()[1] if self.answer is None else self.answer

    def approve(self, **more):
        args = {"stage": "LIVE_SMALL", "account_id": 7, "capital": 500 * 10**8, "leverage_bp": 10_000, "days": 90} | more  # fmt: skip
        approve(self.cfg, self.conn, self.cid, **args, who="子", sign=lambda p: keys.sign(self.key, p),
                ask=self.ask, show=self.shown.append, clock=lambda: NOW)  # fmt: skip

    def refused(self, why, **more):
        before = store.get(self.conn, self.cid)["stage"]
        with pytest.raises(Refused, match=why):
            self.approve(**more)
        assert store.get(self.conn, self.cid)["stage"] == before
        assert self.conn.execute("select count(*) as n from approval").fetchone()["n"] == 0


@pytest.fixture
def world(conn, paper, tmp_path):
    cid = paper()
    job = store.enqueue_backtest(conn, cid, PARAMS, "env")
    store.finish_backtest(conn, job["id"], result={**RESULT, "risk_blocked": False})
    store.propose(conn, cid, "赌的是动量\x1b[2J，横盘会亏")
    for gate in range(1, 6):
        pass_gate(conn, cid, gate, True)
    return World(conn, tmp_path, cid)


def pass_gate(conn, cid, gate, ok):
    # 起点用数据库的钟：它在容器里，和本机会差几毫秒到几十毫秒，拿两边的钟比先后，测试偶尔会红
    conn.execute(
        "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, %s, %s, %s, "
        "jsonb_build_object('score', %s::int, 'start_ns', (extract(epoch from now()) * 1000000)::bigint * 1000))",
        (cid, gate, f"{ok}", ok, gate),
    )


def test_approval_covers_exactly_what_was_shown(world):
    world.approve()
    d = store.deployments(world.conn)[0]
    assert d["stage"] == "LIVE_SMALL"
    public = world.key.public_key()
    public.verify(bytes.fromhex(d["signature"]), d["payload"].encode())
    assert isinstance(public, Ed25519PublicKey) and d["key_id"] == keys.key_id(keys.public_hex(public))  # fmt: skip
    assert json.loads(d["payload"]) == {
        "purpose": "quant-strategy-approval", "version": 1, "sha256": d["wasm_sha256"], "stage": "LIVE_SMALL",
        "strategy_id": d["strategy_id"], "account_id": 7, "max_capital": 500 * 10**8, "max_leverage_bp": 10_000,
        "issued_at_ns": NOW, "expires_at_ns": NOW + 90 * DAY_NS,
    }  # fmt: skip
    text = "\n".join(world.shown)
    assert "fn a() {}" in text and "赌的是动量<U+001B>[2J" in text and "\x1b" not in text
    assert "！！" not in text and "降下来过" not in text and '"fee_mult": 1.0' in text
    assert "门 5（模拟盘）过" in text and d["wasm_sha256"] in text and "资金上限 500，" in text


def test_second_approval_moves_to_live(world):
    world.approve()
    world.approve(stage="LIVE", capital=5_000 * 10**8)
    assert store.deployments(world.conn)[0]["stage"] == "LIVE"


def test_a_backtest_that_does_not_reproduce_is_refused(world):
    world.local = {**RESULT, "metrics": {**RESULT["metrics"], "sharpe": 1.4999999999999998}}
    world.refused(r"metrics\.sharpe：本地 1\.4999999999999998，登记库 1\.5")
    world.local = RESULT
    world.code = 3  # 本地有单子被风控拦下，登记库里没有
    world.refused("risk_blocked：本地 True，登记库 False")
    world.code = 4
    world.refused("退出码 4：策略 panic")


def test_a_swapped_module_is_refused(world):
    world.conn.execute("update candidate set wasm = 'evil'")
    world.refused("哈希对不上")


def test_gates_must_all_have_passed(world):
    pass_gate(world.conn, world.cid, 5, False)  # 后来又跑了一次，没过：以最近一次为准
    world.refused("门 5（模拟盘）")
    world.conn.execute("delete from gate_result where gate in (3, 5)")
    world.refused("门 3（锁箱）、门 5（模拟盘）")


def test_after_a_demotion_the_old_paper_result_does_not_count(world):
    world.approve()
    store.set_stage(world.conn, world.cid, "PAPER", who="decay", why="回撤\x1b太大")
    with pytest.raises(Refused, match="上一次进模拟盘"):
        world.approve()
    assert store.get(world.conn, world.cid)["stage"] == "PAPER"
    world.conn.execute("delete from gate_result where gate = 5")
    pass_gate(world.conn, world.cid, 5, True)  # 重新跑满了
    world.shown.clear()
    world.approve()
    text = "\n".join(world.shown)  # 降级过这件事，签的人要看得到
    assert "从实盘降下来过" in text and "decay：回撤<U+001B>太大" in text
    world.approve()  # 在实盘里续签，门 5 的结果还是这一轮的，算数


def test_a_demotion_while_the_human_is_reading_is_not_overturned(world):
    """屏幕上是 LIVE_SMALL → LIVE_SMALL。看源码的工夫里降级了，这份签名不能把它推回去。"""
    world.approve()

    def ask(prompt):
        store.set_stage(world.conn, world.cid, "PAPER", who="decay", why="回撤太大")
        return World.ask(world, prompt)

    world.ask = ask
    with pytest.raises(ValueError, match="看的时候是 LIVE_SMALL，现在是 PAPER"):
        world.approve()
    assert store.get(world.conn, world.cid)["stage"] == "PAPER"
    assert world.conn.execute("select count(*) as n from approval").fetchone()["n"] == 1


def test_the_human_sees_why_a_backtest_is_not_to_be_trusted(world):
    params = PARAMS | {"fee_mult": 0.0, "to": "2026-06-01"}
    world.local = RESULT | {"trading": {"risk_rejects": 12}, "missing_minutes": {"X\x1b": 9}}
    world.code = 3
    world.conn.execute("update backtest set params = %s, result = %s", (json.dumps(params), json.dumps(world.local | {"risk_blocked": True})))  # fmt: skip
    world.approve()
    text = "\n".join(world.shown)
    assert '"fee_mult": 0.0' in text and "！！注意：手续费算少了" in text and "滑点算少" not in text
    assert "风控拦下 12 次" in text and "绩效不可信" in text
    assert "实际只有 2025-01-01 到 2026-01-01" in text and "X<U+001B> 缺 9 分钟" in text


def test_the_human_sees_how_soon_the_circuit_would_trip_at_the_approved_leverage(world):
    """回测里没有交易机的熔断。签的人要在夏普旁边看到多久会被锁住，而且按他现在批的杠杆算，不是 1 倍的。"""

    def shown(leverage_bp):
        world.shown.clear()
        world.approve(leverage_bp=leverage_bp)
        [line] = [s for s in world.shown if s.startswith("熔断：")]
        return line

    assert "不满一年" in shown(10_000)  # 从没交易过
    # 每月 10 号盘中跌 1.6%，当天涨回来
    day = (HOURS.astype("datetime64[D]") - HOURS.astype("datetime64[M]")).astype(int) + 1
    world.usd[(day == 10) & (HOURS.astype(int) % 24 == 5)] = 9_840
    line = shown(10_000)
    assert "当日亏 3.0% 只许减仓，回撤 10.0% 停机" in line and "按这次批的 1 倍杠杆" in line
    assert "16 次里 14 天内被锁住的 0%" in line and "中位数在一年以上" in line
    line = shown(20_000)  # 2 倍就是一天亏 3.2%
    assert "按这次批的 2 倍杠杆" in line and "16 次里 14 天内被锁住的 100%" in line
    assert "中位第 10 天" in line


@pytest.mark.parametrize(
    "more, why",
    [
        ({"stage": "LIVE"}, "不能直接批到 LIVE"),
        ({"stage": "PAPER"}, "要批准"),
        ({"capital": 0}, "大于 0"),
        ({"days": -1}, "大于 0"),
    ],
)
def test_wrong_requests_are_refused(world, more, why):
    world.refused(why, **more)


def test_an_account_that_cannot_be_used_is_refused_before_anything_runs(world, paper):
    """重跑回测、看源码、输口令要好几分钟，编号不对要在这之前说。"""
    world.cfg.run_backtest = None  # 走到重跑这一步就会报别的错
    with pytest.raises(ValueError, match="账户 101 是模拟账户"):
        world.approve(account_id=101)
    other = paper("b", 102)
    store.record_approval(world.conn, other, was="PAPER", payload='{"stage": "LIVE_SMALL", "account_id": 7}', signature="", key_id="", who="子")  # fmt: skip
    with pytest.raises(ValueError, match=f"账户 7 正给候选 {other} 用"):
        world.approve()
    assert world.shown == []


def test_the_human_sees_the_note_the_evolution_loop_wrote(world):
    """进化循环的说明存在它自己的表里。只建了登记库的库没有那张表，不能报错。"""

    def shown():
        world.shown.clear()
        world.approve()
        return "\n".join(world.shown)

    assert "赌的是动量" in shown() and "进化循环" not in shown()
    world.conn.execute((keys.REPO / "research/evolve/schema.sql").read_text())
    write = "insert into strategy_note (candidate_id, model, prompt_version, text) values (%s, 'm', 'v', %s)"
    world.conn.execute(write, (world.cid, "七天涨跌定方向\x1b"))
    text = shown()
    assert "赌的是动量" in text and "七天涨跌定方向<U+001B>" in text
    world.conn.execute("delete from proposal")
    text = shown()
    assert "七天涨跌定方向" in text and "说不出道理" not in text
    world.conn.execute("delete from strategy_note")
    assert "没有。说不出道理的策略不该批" in shown()


def test_nothing_is_signed_unless_the_sentence_matches(world):
    for answer in ("", "y", "批准", f"批准候选 {world.cid} 进入 LIVE_SMALL，账户 7，资金 5000"):
        world.answer = answer
        world.refused("确认的文字不一致")


def test_without_a_backtest_there_is_nothing_to_compare(world):
    world.conn.execute("delete from backtest")
    world.refused("没有这个候选跑完的回测")


def test_differences_say_where():
    a = {"m": {"x": 1, "y": [1, 2]}, "only_here": 0}
    b = {"m": {"x": 2, "y": [1, 3]}, "only_there": 0}
    assert differences(a, a) == []
    assert differences(a, b) == [
        "m.x：本地 1，登记库 2", "m.y.1：本地 2，登记库 3", "only_here：只有本地有", "only_there：只有登记库有",
    ]  # fmt: skip
    assert differences({"y": [1]}, {"y": [1, 2]}) == ["y：本地 [1]，登记库 [1, 2]"]


def test_text_that_would_fool_the_terminal_is_made_visible():
    # 从右往左的控制符能让屏幕上的代码和真正的代码不一样（CVE-2021-42574）
    assert plain("a\u202eb\r\x1b[1mc\n\t中文") == "a<U+202E>b<U+000D><U+001B>[1mc\n\t中文"


def test_command_line_amounts_are_exact():
    from argparse import ArgumentTypeError

    from research.approval.__main__ import fixed

    assert fixed(8)("0.1") == 10_000_000 and fixed(8)("500") == 500 * 10**8 and fixed(4)("1.5") == 15_000  # fmt: skip
    for bad in ("0", "-1", "0.123456789", "nan", "inf", "x", "1e30"):
        with pytest.raises(ArgumentTypeError):
            fixed(8)(bad)

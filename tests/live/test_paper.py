"""门 5：跑满 14 天、偏差在阈值内。比对函数用假的，只核对这边传过去的时间段和判断。"""

import json
from datetime import UTC, date, datetime

import numpy as np
import pytest

from research.data import colfile
from research.gates import paper as gate
from research.gates.__main__ import check_paper, start_paper
from research.mcp_server.server import DAY_NS, Config
from research.registry import build, store
from tests.approval.test_stages import sign

TODAY = (datetime(2030, 1, 1, tzinfo=UTC) - datetime(1970, 1, 1, tzinfo=UTC)).days
NOW = TODAY * DAY_NS + 5 * 3600 * 10**9
GOOD = gate.Deviation(ok=True, paper_return=0.0098, backtest_return=0.01, paper_fills=40, backtest_fills=38,
                      breaches=[], metrics={"return_bp": -2.0})  # fmt: skip


@pytest.fixture
def cfg(tmp_path):
    refdata = tmp_path / "refdata.json"
    refdata.write_text(json.dumps({"instruments": [{"id": 1}, {"id": 2}]}))
    return Config(database_url="", lockbox_start=date(2026, 6, 1), data_dir=tmp_path, refdata=refdata)  # fmt: skip


def minutes(conn, day, count=1440, *, first=0, mode="paper", account=101):
    """day 是相对今天的天数，-1 是昨天。从那天的第 first 分钟起写 count 分钟。"""
    conn.execute(
        "insert into live_equity select %s, (%s::bigint * 1440 + i) * 60000000000, %s, 1, 0, 0, 0 from generate_series(%s::int, %s::int) i",
        (account, TODAY + day, mode, first, first + count - 1),
    )


def run(cfg, conn, cid, got=GOOD):
    asked = []

    def compare(cfg_, conn_, d, wasm, start, end):
        assert d["candidate_id"] == cid and wasm == store.wasm(conn, cid)
        asked.append((start / DAY_NS - TODAY, end / DAY_NS - TODAY))
        return got

    out = gate.run_paper_gate(cfg, conn, cid, compare, NOW)
    saved = conn.execute("select passed, detail from gate_result where gate = 5").fetchone()
    assert saved == {"passed": out["passed"], "detail": out["detail"]}
    return out, asked


@pytest.fixture
def running(conn, paper):
    cid = paper()
    conn.execute("update stage_change set created = '2029-12-01' where to_stage = 'PAPER'")
    return cid


def test_fourteen_full_days_and_a_small_gap_pass(cfg, conn, running):
    for d in range(-14, 0):
        minutes(conn, d, 1368)  # 95%
    minutes(conn, 0, 300)  # 今天还没过完，不算
    out, asked = run(cfg, conn, running)
    assert out["passed"] and asked == [(-14, 0)]
    text = gate.describe(running, out)
    assert (
        "连续跑满 14 天" in text and "模拟盘 0.98%，回测 1.00%" in text and "可以由人批准" in text
    )
    assert store.get(conn, running)["stage"] == "PAPER"  # 过了也不自动往上走


@pytest.mark.parametrize("spoil", ["短一天", "中间断过", "有一天只跑了一半", "是进模拟盘之前的", "是实盘的"])  # fmt: skip
def test_days_that_do_not_count(cfg, conn, running, spoil):
    for d in range(-13 if spoil == "短一天" else -20, 0):
        if d == -5 and spoil == "中间断过":
            continue
        minutes(conn, d, 700 if d == -5 and spoil == "有一天只跑了一半" else 1440, mode="live" if spoil == "是实盘的" else "paper")  # fmt: skip
    if spoil == "是进模拟盘之前的":  # 28 日零点进来，头一天留给建仓，从 29 日算起
        conn.execute("update stage_change set created = '2029-12-28' where to_stage = 'PAPER'")
    out, asked = run(cfg, conn, running)
    days = {"短一天": 13, "是进模拟盘之前的": 3, "是实盘的": 0}.get(spoil, 4)
    assert not out["passed"] and asked == [] and out["detail"]["days"] == days
    assert f"只有 {days} 天" in gate.describe(running, out)


@pytest.mark.parametrize(
    "change, why",
    [
        ({"ok": False, "breaches": ["return_bp 是 -80，阈值 50"]}, "return_bp 是 -80"),
        ({"ok": False}, "没说是哪一项"),
        ({"paper_fills": 0}, "没有成交"),  # 两边都不动，偏差当然是 0，不能算过
        ({"backtest_fills": 0}, "没有成交"),
    ],
)
def test_a_deviation_stops_it(cfg, conn, running, change, why):
    for d in range(-14, 0):
        minutes(conn, d)
    out, _ = run(cfg, conn, running, gate.Deviation(**GOOD.__dict__ | change))
    assert not out["passed"] and why in gate.describe(running, out)


def test_the_period_starts_and_ends_where_equity_is_known(cfg, conn, running):
    """00:30 才启动的那天也有 95% 的分钟，但它的零点没有权益，比对会报错。起点要往后挪一天，否则永远卡在这里。"""
    minutes(conn, -15, 1410, first=30)
    for d in range(-14, 0):
        minutes(conn, d, first=1 if d == -14 else 0, count=1439 if d == -14 else 1440)
    out, asked = run(cfg, conn, running)
    assert out["passed"] and asked == [(-14, 0)]  # -14 天的零点整没有，但前一分钟有


def test_a_gap_at_midnight_pulls_the_end_in(cfg, conn, running):
    for d in range(-15, 0):
        minutes(conn, d, 1400 if d == -1 else 1440)  # 昨天 23:20 断了，今天还没恢复
    out, asked = run(cfg, conn, running)
    assert asked == [(-15, -1)] and out["detail"]["days"] == 14


def test_one_candidate_that_cannot_be_checked_does_not_stop_the_rest(cfg, conn, paper, monkeypatch, capsys):  # fmt: skip
    a, b = paper("a", 101), paper("b", 102)
    conn.execute("update stage_change set created = '2029-12-01' where to_stage = 'PAPER'")
    for d in range(-14, 0):
        minutes(conn, d)

    def broken(*args):
        raise RuntimeError("没法比")

    monkeypatch.setattr(gate, "aligned", broken)
    monkeypatch.setattr("research.gates.__main__.time.time_ns", lambda: NOW)
    with pytest.raises(SystemExit, match=f"候选 {a}：没查成，RuntimeError：没法比"):
        check_paper(cfg, conn, [])
    assert f"候选 {b}：模拟盘连续跑满 0 天" in capsys.readouterr().out


def test_a_backtest_shorter_than_the_paper_run_says_which_data_is_missing(cfg, conn, running):
    """官方行情按月出，跑门 5 时当月的多半还没有。要说清楚差到哪天、怎么补，不能只说某一刻没有权益。"""

    def short(cfg_, wasm, params, out):
        end = NOW // DAY_NS * DAY_NS - 3 * DAY_NS
        i64 = lambda *v: np.array(v, dtype="<i8")  # noqa: E731
        colfile.write_dataset(out / "equity", {"time_ns": i64(end), "equity": i64(10**12)})
        colfile.write_dataset(out / "fills", {k: i64(1) for k in ("ts_ns", "instrument_id", "side", "is_maker", "price", "qty", "fee")})  # fmt: skip
        (out / "result.json").write_text(json.dumps({"equity": {"initial": "10000"}, "params": {"leverage_bp": 10_000}}))  # fmt: skip
        return 0, ""

    cfg.run_backtest = short
    for d in range(-14, 0):
        minutes(conn, d)
    with pytest.raises(RuntimeError, match="行情只到 2029-12-29 00:00，模拟盘要比到 2030-01-01 00:00.*research.align.fetch"):  # fmt: skip
        gate.run_paper_gate(cfg, conn, running, gate.aligned, NOW)


def test_only_for_strategies_in_paper(cfg, conn, running):
    sign(conn, running)
    with pytest.raises(ValueError, match="不在模拟盘"):
        run(cfg, conn, running)


def test_start_paper_command(cfg, conn, capsys):
    cid = store.submit(conn, "fn x() {}", build=lambda s: build.Result(wasm=b"\0asm"))["id"]
    args = [str(cid), "--account", "101", "--capital", "5000", "--leverage", "2", "--instruments"]
    with pytest.raises(SystemExit, match="没有这些品种编号：\\[9\\]"):
        start_paper(cfg, conn, [*args, "1,9"])
    with pytest.raises(ValueError, match="不能从 CANDIDATE"):
        start_paper(cfg, conn, [*args, "1"])
    store.set_stage(conn, cid, "DEDUP", who="gates", why="")
    start_paper(cfg, conn, [*args, "2,1"])
    d = store.deployments(conn)[0]
    assert (d["stage"], d["capital"], d["leverage_bp"], d["instruments"]) == ("PAPER", 5000 * 10**8, 20_000, [1, 2])  # fmt: skip
    assert f"策略号 {d['strategy_id']}" in capsys.readouterr().out

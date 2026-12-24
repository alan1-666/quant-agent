"""门 5：跑满 14 天、偏差在阈值内。比对函数用假的，只核对这边传过去的时间段和判断。"""

import json
import math
import re
from datetime import UTC, date, datetime

import numpy as np
import pytest

from research.data import colfile
from research.gates import paper as gate
from research.gates.__main__ import check_paper, start_paper
from research.mcp_server.server import DAY_NS, Config
from research.registry import build, spec, store
from tests.approval.test_stages import sign

TODAY = (datetime(2030, 1, 1, tzinfo=UTC) - datetime(1970, 1, 1, tzinfo=UTC)).days
NOW = TODAY * DAY_NS + 5 * 3600 * 10**9
GOOD = gate.Deviation(ok=True, paper_return=0.0098, backtest_return=0.01, paper_fills=40, backtest_fills=38,
                      breaches=[], metrics={"return_bp": -2.0})  # fmt: skip


@pytest.fixture
def cfg(tmp_path):
    refdata = tmp_path / "refdata.json"
    refdata.write_text(json.dumps({"instruments": [{"id": i, "venue": "binance_um", "price_exp": 2, "qty_exp": 3} for i in (1, 2)]}))  # fmt: skip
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
    if spoil == "是进模拟盘之前的":
        conn.execute("update stage_change set created = '2029-12-28' where to_stage = 'PAPER'")
    out, asked = run(cfg, conn, running)
    days = {"短一天": 13, "是实盘的": 0}.get(spoil, 4)
    assert not out["passed"] and asked == [] and out["detail"]["days"] == days
    assert f"只有 {days} 天" in gate.describe(running, out)


def test_the_reasons_say_what_is_really_wrong(cfg, conn, running):
    """同一个策略号写成了实盘的，要单独说出来，也不能凑进模拟盘的分钟数。今天还没过完，不能说它没跑满。"""
    for d in range(-31, 0):  # 从进模拟盘的 12-01 起
        minutes(conn, d, 700 if d == -5 else 1440)
    minutes(conn, -5, 740, first=700, mode="live")
    minutes(conn, 0, 300)
    out, _ = run(cfg, conn, running)
    assert out["detail"]["failures"] == [
        "连续跑满的只有 4 天，至少要 14 天",
        "账户 101 上还有策略 1（live）的权益记录，登记库里这个账户该跑策略 1（paper）",
        "有 1 天没跑满，最近的是 2029-12-27，1440 分钟里只有 700 分钟有权益记录",
    ]


def test_only_the_last_fourteen_days_are_compared(cfg, conn, running):
    """刚进来时空仓，差出来的收益不能永远留在累计值里。"""
    for d in range(-30, 0):
        minutes(conn, d)
    out, asked = run(cfg, conn, running)
    assert out["passed"] and out["detail"]["days"] == 30 and asked == [(-14, 0)]
    assert "连续跑满 30 天，比的是最近 14 天" in gate.describe(running, out)


def fill(conn, seq, day):
    conn.execute("insert into live_fill values (101, %s, 1, 'paper', 1, 1, %s, 1, 1, false, 1, 1, 0)", (seq, round((TODAY + day) * DAY_NS)))  # fmt: skip


@pytest.mark.parametrize(
    "entered, off, fills, says",
    [
        (-20, None, [-9.5], "从 2029-12-12 连续跑起，到 2029-12-22 12:00 才第一次成交.*2030-01-06 以后"),
        (-20, None, [-15, -9.5], None),  # 比对之前就调过仓了，偏差是真的
        (-20, -17, [-18, -9.5], "从 2029-12-16 连续跑起，到 2029-12-22 12:00"),  # 断过，断之前的不算
        (-14.5, None, [-14.4, -13.9], None),  # 中午进来的，当天就建了仓。那天没跑满，但不是断过
        (-20, None, [], None),
    ],
)  # fmt: skip
def test_a_late_first_trade_is_pointed_out(cfg, conn, running, entered, off, fills, says):
    """隔几天才换仓的策略，进来以后要等一阵两边仓位才一样。没过时要说出来，还要说几号再来。"""
    at = datetime.fromtimestamp((TODAY + entered) * 86400, UTC)
    conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (at,))
    for d in range(math.floor(entered), 0):
        if d != off:
            missed = round(max(0, entered - d) * 1440)  # 进来那天，进来之前的几分钟
            minutes(conn, d, 1440 - missed, first=missed)
    for i, day in enumerate(fills):
        fill(conn, i, day)
    out, asked = run(cfg, conn, running, gate.Deviation(**GOOD.__dict__ | {"ok": False, "breaches": ["收益差"]}))  # fmt: skip
    assert asked == [(-14, 0)] and out["detail"]["failures"][0] == "收益差"
    rest = out["detail"]["failures"][1:]
    assert re.search(says, rest[0]) if says else rest == []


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


@pytest.mark.parametrize(
    "bars_from, tested, traded, ok",
    [
        (-30, [-13.9], [-14.5], False),  # 比对开始时模拟盘已经有仓位，回测还空着：在预热
        (-30, [-14.1], [-14.5], True),
        (-30, [-9.9], [-9.9], True),  # 两边都在等同一个换仓日
        (-30, [-9.9], [-31, -9.9], True),  # 上一次在模拟盘时的成交，和这次无关
        (-13.5, [], [], False),
    ],
)
def test_history_too_short_to_warm_up_is_an_error(cfg, conn, running, bars_from, tested, traded, ok):  # fmt: skip
    """拿还在预热的回测去比，会把好的模拟盘说成有偏差。这是数据没给够，不能记成没过。"""
    ns = lambda days: np.array([round((TODAY + d) * DAY_NS) for d in days], dtype="<i8")  # noqa: E731

    def backtest(cfg_, wasm, params, out):
        n = len(tested)
        at = np.arange(ns([bars_from])[0], TODAY * DAY_NS + 1, 60 * 10**9, dtype="<i8")
        colfile.write_dataset(out / "equity", {"time_ns": at, "equity": np.full(len(at), 10**12, dtype="<i8")})  # fmt: skip
        ones = dict.fromkeys(("instrument_id", "side", "price", "qty"), np.ones(n, dtype="<i8"))
        zeros = dict.fromkeys(("is_maker", "fee"), np.zeros(n, dtype="<i8"))
        colfile.write_dataset(out / "fills", {"ts_ns": ns(tested), **ones, **zeros})
        (out / "result.json").write_text(json.dumps({"equity": {"initial": "10000"}, "params": {"leverage_bp": 10_000}}))  # fmt: skip
        return 0, ""

    cfg.run_backtest = backtest
    cfg.refdata.write_text(json.dumps({"instruments": [{"id": 1, "price_exp": 2, "qty_exp": 3}]}))
    conn.execute("update stage_change set created = '2029-12-12' where to_stage = 'PAPER'")
    for d in range(-20, 0):
        minutes(conn, d)
    for i, day in enumerate(traded):
        fill(conn, i, day)
    if ok:
        gate.run_paper_gate(cfg, conn, running, gate.aligned, NOW)
        return
    why = (
        "到比对的起点 2029-12-18 00:00，同期回测还没开始交易.*--from 要从进模拟盘那天（2029-12-12）"
    )
    with pytest.raises(RuntimeError, match=why):
        gate.run_paper_gate(cfg, conn, running, gate.aligned, NOW)
    assert conn.execute("select from gate_result where gate = 5").fetchone() is None


def test_only_for_strategies_in_paper(cfg, conn, running):
    sign(conn, running)
    with pytest.raises(ValueError, match="不在模拟盘"):
        run(cfg, conn, running)


def test_start_paper_command(cfg, conn, capsys, monkeypatch):
    monkeypatch.setattr(spec, "bars", lambda wasm: (60, 168))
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


@pytest.mark.parametrize("venue, most", [("binance_um", 288_000), ("hyperliquid", 4_900), ("uniswap_v3_arb", 60)])  # fmt: skip
def test_a_warmup_longer_than_the_trader_loads_never_uses_up_the_deployment(cfg, conn, monkeypatch, venue, most):  # fmt: skip
    """交易进程会拒绝它。一个候选只能部署一次，所以要在部署之前说。"""
    cid = store.submit(conn, "fn x() {}", build=lambda s: build.Result(wasm=b"\0asm"))["id"]
    store.set_stage(conn, cid, "DEDUP", who="gates", why="")
    cfg.refdata.write_text(json.dumps({"instruments": [{"id": 9, "venue": venue}]}))
    args = [str(cid), "--account", "101", "--instruments", "9"]
    monkeypatch.setattr(spec, "bars", lambda wasm: (1, most + 1))
    with pytest.raises(SystemExit, match=f"预热要 {most + 1} 分钟的历史，交易进程在 {venue} 启动时最多补 {most} 分钟"):  # fmt: skip
        start_paper(cfg, conn, args)
    assert store.deployments(conn) == [] and store.get(conn, cid)["stage"] == "DEDUP"
    monkeypatch.setattr(spec, "bars", lambda wasm: (1, most))
    start_paper(cfg, conn, args)
    assert len(store.deployments(conn)) == 1


def test_the_skill_tells_the_same_history_as_the_trader_config():
    """技能里的数字是给模型看的，只能写死，所以和样例对一遍。"""
    trader = json.loads((build.REPO / "config/trader.example.json").read_text())
    want = {v["name"]: v.get("history_minutes", trader["history_minutes"]) for v in trader["venues"]}  # fmt: skip
    text = (build.REPO / "agent/skills/strategy-research/SKILL.md").read_text()
    rows = [[c.strip() for c in line.strip("|").split("|")] for line in text.splitlines() if line.startswith("|")]  # fmt: skip
    (head,) = [r for r in rows if "`binance_um`" in r[1]]
    (row,) = [r for r in rows if r[0].startswith("预热最多")]
    got = {re.search("`(.*)`", h)[1]: int(re.match(r"\d+", c)[0]) for h, c in zip(head[1:], row[1:], strict=True)}  # fmt: skip
    assert got == want


def test_the_spec_is_read_from_the_module_itself():
    wasm = build.REPO / "target/wasm32-unknown-unknown/release/strategy_module.wasm"
    if not wasm.exists():
        pytest.skip("先编好种子策略：scripts/build_strategy.sh")
    assert spec.bars(wasm.read_bytes()) == (60, 168)  # strategies/seed 声明的
    with pytest.raises(ValueError, match="读不出策略的声明"):
        spec.bars(b"\0asm")


@pytest.mark.parametrize(
    "entered, loaded, traded, first_bar",
    [
        ((10, 17, 3), (10, 19, 0), (11, 0, 2), 11),  # 装上以后的第一根整点线
        ((10, 59, 30), (11, 1, 0), (11, 0, 2), 11),  # 11 点那根已经做了，第一条权益才记下来
        ((10, 59, 30), (11, 1, 0), (15, 0, 2), 12),
        ((11, 0, 0), (11, 0, 0), None, 11),
    ],
)
def test_spot_is_compared_with_a_backtest_that_starts_when_the_paper_run_did(cfg, conn, running, monkeypatch, entered, loaded, traded, first_bar):  # fmt: skip
    """现货按手里剩的钱下单，所以两边要同一根 K 线、同样足额开始，往前只多给预热。"""
    day = TODAY - 20
    ns = lambda hms: day * DAY_NS + (hms[0] * 3600 + hms[1] * 60 + hms[2]) * 10**9  # noqa: E731
    monkeypatch.setattr(spec, "bars", lambda wasm: (60, 50))
    cfg.refdata.write_text(json.dumps({"instruments": [{"id": 1, "venue": "v", "symbol": "S", "kind": "spot", "price_exp": 2, "qty_exp": 3}]}))  # fmt: skip
    conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (datetime.fromtimestamp(ns(entered) // 10**9, UTC),))  # fmt: skip
    first = loaded[0] * 60 + loaded[1]
    minutes(conn, -20, 1440 - first, first=first)
    for d in range(-19, 0):
        minutes(conn, d)
    if traded:
        fill(conn, 1, (ns(traded) / DAY_NS) - TODAY)
    fill(conn, 2, -10)

    def bars(since):
        at = np.arange(since, TODAY * DAY_NS, 60 * 10**9, dtype="<i8")
        colfile.write_dataset(cfg.data_dir / "v/S/bars", {"open_time_ns": at, "open": at + 1})

    seen = []

    def backtest(cfg_, wasm, params, out):
        got = colfile.read_dataset(cfg_.data_dir / "v/S/bars")
        assert (got["open"] == got["open_time_ns"] + 1).all()
        seen.append(int(got["open_time_ns"][0]))
        at = np.arange(seen[0], TODAY * DAY_NS + 1, 60 * 10**9, dtype="<i8")
        colfile.write_dataset(out / "equity", {"time_ns": at, "equity": np.full(len(at), 10**12, dtype="<i8")})  # fmt: skip
        ones = dict.fromkeys(("instrument_id", "side", "price", "qty"), np.ones(1, dtype="<i8"))
        zeros = dict.fromkeys(("is_maker", "fee"), np.zeros(1, dtype="<i8"))
        colfile.write_dataset(out / "fills", {"ts_ns": np.array([seen[0] + DAY_NS]), **ones, **zeros})  # fmt: skip
        (out / "result.json").write_text(json.dumps({"equity": {"initial": "10000"}, "params": {"leverage_bp": 10_000}}))  # fmt: skip
        return 0, ""

    cfg.run_backtest = backtest
    want = day * DAY_NS + (first_bar - 50) * 3600 * 10**9
    bars(want + 60 * 10**9)
    with pytest.raises(RuntimeError, match="往前预热要从 2029-12-"):  # 少一分钟都不拿短的凑合
        gate.run_paper_gate(cfg, conn, running, gate.aligned, NOW)
    bars(want - 30 * DAY_NS)
    gate.run_paper_gate(cfg, conn, running, gate.aligned, NOW)
    assert seen == [want]

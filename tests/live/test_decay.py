"""衰减监控：人为把实盘改差，要能自己降下来；没坏的不动。"""

import json
from datetime import UTC, date, datetime

import numpy as np
import pytest

from research.data import colfile
from research.gates.evaluate import START
from research.live import decay
from research.mcp_server.server import DAY_NS, Config
from tests.approval.test_stages import sign, stage

LOCKBOX = date(2026, 6, 1)
CAPITAL = 500 * 10**8
TODAY = (datetime(2030, 1, 1, tzinfo=UTC) - datetime(1970, 1, 1, tzinfo=UTC)).days
NOW = TODAY * DAY_NS + 3600 * 10**9  # 每天零点以后跑


def backtest_daily() -> np.ndarray:
    """回测每天的盈亏率：前 100 天攒 K 线没有仓位，之后平均每天赚 0.2%、波动 1%。"""
    n = (LOCKBOX - START).days
    out = np.random.default_rng(1).normal(0.002, 0.01, n)
    out[:100] = 0
    return out


@pytest.fixture
def cfg(tmp_path):
    def run(cfg_, wasm, p, out):
        equity = 10_000 * (1 + np.cumsum(backtest_daily()))
        t0 = (START - date(1970, 1, 1)).days * DAY_NS
        i64 = np.empty(0, dtype="<i8")
        colfile.write_dataset(out / "equity", {"time_ns": t0 + np.arange(1, len(equity) + 1, dtype="<i8") * DAY_NS, "equity": (equity * 1e8).astype("<i8")})  # fmt: skip
        colfile.write_dataset(out / "fills", dict.fromkeys(("ts_ns", "instrument_id", "side", "is_maker", "price", "qty", "fee"), i64))  # fmt: skip
        (out / "result.json").write_text(json.dumps({"equity": {"initial": "10000"}}))
        return 0, ""

    (tmp_path / "refdata.json").write_text('{"instruments": []}')
    return Config(database_url="", lockbox_start=LOCKBOX, data_dir=tmp_path, refdata=tmp_path / "refdata.json", run_backtest=run)  # fmt: skip


def go_live(conn, cid, days_ago, leverage_bp=10_000, capital=CAPITAL, to="LIVE_SMALL"):
    sign(conn, cid, to, max_capital=capital, max_leverage_bp=leverage_bp)
    at = datetime.fromtimestamp((TODAY - days_ago) * 86400, UTC)
    conn.execute("update approval set created = %s where id = (select max(id) from approval)", (at,))  # fmt: skip


def write_equity(conn, daily, *, base=CAPITAL, end=TODAY, mode="live"):
    """daily 是每天的盈亏率（对资金），最后一天在 end 那天零点收盘。"""
    equity = base + np.concatenate([[0], np.cumsum(daily)]) * CAPITAL
    for i, e in enumerate(equity):
        ts = (end - len(daily) + i) * DAY_NS
        conn.execute(
            "insert into live_equity (account_id, ts_ns, mode, strategy_id, equity, fees, funding) values (7, %s, %s, 1, %s, 0, 0)",
            (ts, mode, int(e)),
        )


def test_a_healthy_strategy_stays(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 80)
    write_equity(conn, backtest_daily()[500:580])
    lines, errors = decay.check(cfg, conn, NOW)
    assert errors == [] and "正常，80 天" in lines[0] and stage(conn, cid) == "LIVE_SMALL"


def test_a_decayed_strategy_is_demoted_with_an_event(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 80)
    write_equity(conn, backtest_daily()[500:580] - 0.005)  # 每天少赚 0.5%
    lines, _ = decay.check(cfg, conn, NOW)
    assert "降回模拟盘" in lines[0] and "60 天夏普" in lines[0] and stage(conn, cid) == "PAPER"
    event = conn.execute("select kind, scope, detail from live_event").fetchone()
    assert (event["kind"], event["scope"]) == ("demoted", "strategy:1") and event["detail"]["failures"]  # fmt: skip
    last = conn.execute("select who, why from stage_change order by id desc limit 1").fetchone()
    assert last["who"] == "decay" and "夏普" in last["why"]
    assert decay.check(cfg, conn, NOW + 1) == ([], [])  # 已经在模拟盘，不再管


def test_under_sixty_days_only_the_drawdown_counts(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 59)
    write_equity(conn, np.full(59, -0.0005))  # 天天亏，夏普极差，但一共才亏 3%
    lines, _ = decay.check(cfg, conn, NOW)
    assert "正常，59 天" in lines[0]
    limit = decay.drawdown(backtest_daily()) * 1.5
    conn.execute("delete from live_equity")
    write_equity(conn, [0.0, limit * 1.01])
    lines, _ = decay.check(cfg, conn, NOW)
    assert "1.5 倍" in lines[0] and "60 天" not in lines[0] and stage(conn, cid) == "PAPER"


def test_todays_loss_counts_for_the_drawdown(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 5)
    write_equity(conn, [0.0] * 5)
    conn.execute(
        "insert into live_equity (account_id, ts_ns, mode, strategy_id, equity, fees, funding) values (7, %s, 'live', 1, %s, 0, 0)",
        (NOW - 1, CAPITAL // 2),
    )
    lines, _ = decay.check(cfg, conn, NOW)
    assert "实盘回撤 -50.0%" in lines[0] and stage(conn, cid) == "PAPER"


def test_leverage_is_divided_out(conn, paper, cfg):
    """两倍杠杆下同样的策略亏得多一倍，不能因此判它衰减。"""
    cid = paper()
    limit = decay.drawdown(backtest_daily()) * 1.5
    go_live(conn, cid, 2, leverage_bp=20_000)
    write_equity(conn, [0.0, limit * 1.9])
    lines, _ = decay.check(cfg, conn, NOW)
    assert f"正常，2 天，回撤 {limit * 0.95:.1%}" in lines[0]


def test_new_terms_start_a_new_window_but_renewals_do_not(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 100)
    go_live(conn, cid, 30)  # 续签，条件一样
    write_equity(conn, backtest_daily()[500:600])
    assert "正常，100 天" in decay.check(cfg, conn, NOW)[0][0]
    # 升到 LIVE，入金 4500：权益跳了 9 倍，不能当成盈利，也不能盖住后面的亏损
    go_live(conn, cid, 10, capital=10 * CAPITAL, to="LIVE")
    conn.execute("update live_equity set equity = equity + %s where ts_ns >= %s", (9 * CAPITAL, (TODAY - 10) * DAY_NS))  # fmt: skip
    line = decay.check(cfg, conn, NOW)[0][0]
    assert "正常，10 天" in line


def test_after_a_demotion_the_old_record_does_not_count(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 80)
    write_equity(conn, np.r_[backtest_daily()[500:577] - 0.005, 0, 0, 0])
    decay.check(cfg, conn, NOW)
    assert stage(conn, cid) == "PAPER"
    at = datetime.fromtimestamp((TODAY - 5) * 86400, UTC)
    conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (at,))
    go_live(conn, cid, 3)  # 重新批准，条件和原来一样，也从头算
    assert "正常，3 天，回撤 0.0%" in decay.check(cfg, conn, NOW)[0][0]


def test_silence_is_an_error_not_a_pass(conn, paper, cfg):
    cid = paper()
    go_live(conn, cid, 10)
    write_equity(conn, [0.0] * 5, end=TODAY - 3)
    lines, errors = decay.check(cfg, conn, NOW)
    assert lines == [] and "3.0 天没有实盘权益" in errors[0] and stage(conn, cid) == "LIVE_SMALL"
    conn.execute("update live_equity set mode = 'paper'")  # 只有模拟盘的记录，也算没有
    assert "10.0 天" in decay.check(cfg, conn, NOW)[1][0]
    go_live(conn, cid, 0, capital=CAPITAL + 1)
    assert "还没有实盘数据" in decay.check(cfg, conn, NOW)[0][0]


def test_formulas_match_hand_and_brute_force():
    # 1 → 1.1 → 0.9 → 0.95：从 1.1 跌到 0.9
    assert decay.drawdown(np.array([0.1, -0.2, 0.05])) == pytest.approx(0.9 / 1.1 - 1)
    assert decay.drawdown(np.array([-0.1, 0.3])) == pytest.approx(-0.1)  # 一开始就亏也算
    x = backtest_daily()[100:400]
    for i, got in enumerate(decay.rolling_drawdown(x, 60)):
        peak, level, worst = 1.0, 1.0, 0.0
        for d in x[i : i + 60]:
            level += d
            peak = max(peak, level)
            worst = min(worst, level / peak - 1)
        assert got == pytest.approx(worst)

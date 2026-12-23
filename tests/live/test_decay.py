"""衰减监控：人为把实盘改差，要能自己降下来；没坏的不动。"""

import json
from dataclasses import replace
from datetime import UTC, date, datetime

import numpy as np
import pytest

from research.data import colfile
from research.gates.evaluate import START, rolling_sharpe
from research.live import decay, decay_sim
from research.mcp_server.server import DAY_NS, Config
from research.registry import store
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
    # 训练段的起点从行情里取
    first = np.array([(START - date(1970, 1, 1)).days * DAY_NS], dtype="<i8")
    colfile.write_dataset(tmp_path / "binance_um/BTCUSDT/bars", {"open_time_ns": first})
    return Config(database_url="", lockbox_start=LOCKBOX, data_dir=tmp_path, refdata=tmp_path / "refdata.json", run_backtest=run)  # fmt: skip


def go_live(conn, cid, days_ago, leverage_bp=10_000, capital=CAPITAL, to="LIVE_SMALL", account=7):
    sign(conn, cid, to, account, max_capital=capital, max_leverage_bp=leverage_bp)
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


def test_losses_seen_before_the_silence_still_demote(conn, paper, cfg):
    """亏到停机，之后没有数据：已有的数据就说明它不行，不能因为看不见就留在实盘。"""
    cid = paper()
    go_live(conn, cid, 10)
    write_equity(conn, [0, 0, 0, -0.6], end=TODAY - 2)
    lines, errors = decay.check(cfg, conn, NOW)
    assert stage(conn, cid) == "PAPER" and lines == []
    assert "2.0 天没有实盘权益" in errors[0] and "降回模拟盘。实盘回撤 -60.0%" in errors[0]
    assert conn.execute("select count(*) as n from live_event").fetchone()["n"] == 1


def test_a_half_recorded_last_day_is_not_a_full_day(conn, paper, cfg):
    """断在半路的那天不能凑成第 60 天。"""
    cid = paper()
    go_live(conn, cid, 70)
    write_equity(conn, np.full(59, -0.0005), end=TODAY - 5)
    conn.execute("insert into live_equity select account_id, ts_ns + %s, mode, strategy_id, equity, 0, 0 from live_equity order by ts_ns desc limit 1", (DAY_NS // 2,))  # fmt: skip
    assert "正常，59 天" in decay.check(cfg, conn, NOW)[1][0]


def test_one_failure_does_not_stop_the_others(conn, paper, cfg):
    """查第一个的时候，人刚好把它下线了：降级会失败，第二个照样要降。"""
    a, b = paper("a", 101), paper("b", 102)
    go_live(conn, a, 5), go_live(conn, b, 5, account=8)
    write_equity(conn, [0, 0, 0, -0.6, 0])
    conn.execute("insert into live_equity select 8, ts_ns, mode, 2, equity, fees, funding from live_equity")  # fmt: skip
    run, done = cfg.run_backtest, []

    def retire_first(*args):
        if not done:
            done.append(store.retire(conn, a, who="子", why=""))
        return run(*args)

    lines, errors = decay.check(replace(cfg, run_backtest=retire_first), conn, NOW)
    assert "不能从 RETIRED 变成 PAPER" in errors[0] and "降回模拟盘" in lines[0]
    assert (stage(conn, a), stage(conn, b)) == ("RETIRED", "PAPER")


# 回测：每 20 天跌一次 5%，其余每天涨 0.4%。1.5 倍最大回撤约 7%。
TESTED = np.tile(np.r_[np.full(19, 0.004), -0.05], 30)
# 实盘：赚得更多，但最近 60 天里有一天跌了 6.5%。夏普不差，也没到 1.5 倍，只有「60 天回撤」那条能抓住它。
UP = np.tile([0.012, 0.010], 60)
DIP = np.r_[UP[:5], -0.065, UP[:54]]


def test_the_window_drawdown_rule_catches_what_the_others_miss():
    out = decay.judge(DIP, 60, TESTED)
    assert len(out["failures"]) == 1 and "最近 60 天回撤" in out["failures"][0]
    assert out["60天夏普"]["live"] > out["60天夏普"]["floor"] and out["drawdown"] > out["drawdown_limit"]  # fmt: skip


def test_the_window_is_the_last_sixty_full_days():
    assert decay.judge(DIP, 59, TESTED)["failures"] == []  # 59 天还不查
    # 大跌刚好在 60 个整天的第一天，后面还有今天没过完的一点。把今天算进窗口的话，大跌就被挤出去了
    assert "60 天回撤" in decay.judge(np.r_[-0.065, UP[:59], 0.001], 60, TESTED)["failures"][0]
    # 再过一天，它就真的出窗口了
    assert decay.judge(np.r_[-0.065, UP[:60]], 61, TESTED)["failures"] == []


def test_the_flat_start_of_the_backtest_is_not_part_of_the_distribution(conn, paper, cfg):
    """攒 K 线那段天天是 0，算进去的话回测的窗口会凭空变好或变差，界线就不准了。"""
    cid = paper()
    go_live(conn, cid, 60)
    daily = backtest_daily()[500:560]
    write_equity(conn, daily - daily.mean() - 0.002)  # 夏普很差，肯定降，为的是看事件里记的界线
    decay.check(cfg, conn, NOW)
    got = conn.execute("select detail from live_event").fetchone()["detail"]
    for name, dist in (("夏普", rolling_sharpe), ("回撤", decay.rolling_drawdown)):
        floor = np.quantile(dist(backtest_daily()[100:], 60), 0.05)
        assert floor != pytest.approx(np.quantile(dist(backtest_daily(), 60), 0.05), rel=1e-3)
        assert got[f"60天{name}"]["floor"] == pytest.approx(floor, rel=1e-6)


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


def test_the_simulation_uses_the_real_rule():
    """decay_sim 为了快，一次算完所有日子。第一次要降的日子要和真的规则一天天查出来的一样。"""
    rng = np.random.default_rng(3)
    tested = rng.normal(0.001, 0.01, 600)
    rules = {n: (decay.QUANTILE, n, "峰值") for n in (1, 3, 5)}
    seen = {n: [] for n in rules}
    for mean in np.linspace(-0.004, 0.003, 40):
        live = rng.normal(mean, 0.012, 150)
        why = [" ".join(decay.judge(live[:n], n, tested)["failures"]) for n in range(1, 151)]
        got = decay_sim.alarm_days(live, tested, rules)
        for n in rules:  # 总回撤当天就降；60 天的两条要连着 n 天都低于界线
            hit = ("实盘回撤" in w or all("最近" in x for x in why[d + 1 - n : d + 1] or [""]) for d, w in enumerate(why))  # fmt: skip
            want = next((d for d, h in enumerate(hit, 1) if h), None)
            assert got[n] == want
            seen[n].append(want)
    # 三种情况都要碰到：满 60 天之前就触了回撤线、之后才降、一直没降。连续几天的要真的更晚
    assert min(filter(None, seen[1])) < 60 < max(filter(None, seen[1])) and None in seen[1]
    assert seen[1] != seen[3] != seen[5]


def test_the_simulated_stop_on_capital_matches_a_day_by_day_loop():
    """建议里的「总回撤除以本金」不是现在的规则，没有真规则可比，拿一个最笨的写法比：从最高点亏掉本金的几成。"""

    def lost(daily):
        level = peak = worst = 0.0
        for d in daily:
            level += d
            peak = max(peak, level)
            worst = min(worst, level - peak)
        return worst

    rng = np.random.default_rng(4)
    rules, seen = {base: (0.0, 1, base) for base in ("本金", "峰值")}, []
    for mean in np.linspace(-0.004, 0.003, 40):
        # 回测涨到本金的两倍多，这时除以峰值和除以本金才差得多
        tested, live = rng.normal(0.002, 0.01, 600), rng.normal(mean, 0.012, 150)
        got = decay_sim.alarm_days(live, tested, rules)
        limit = decay.DRAWDOWN_MULT * lost(tested)
        assert got["本金"] == next((n for n in range(1, 151) if lost(live[:n]) < limit), None)
        seen.append((got["本金"], got["峰值"]))
    capital, peak = zip(*seen, strict=True)
    assert None in capital and any(capital) and capital != peak


def test_the_simulation_really_makes_the_strategy_worse(monkeypatch):
    """变差以后几天发现：掉得越多发现得越快，没掉的最慢。"""
    draw = decay_sim.DRAWS["正态分布"]
    days = {s: decay_sim.detect(draw, 40, s) for s in (-1.0, 0.0, decay_sim.GOOD)}
    for rule in decay_sim.RULES:
        bad, flat, good = (np.mean(d[rule]) for d in days.values())
        assert bad < flat < good, rule
    # 第 10 天是变差之前误降的，不算；第 61 天是变差后的第 1 天；一直没发现的按看完的天数记
    monkeypatch.setattr(decay_sim, "simulate", lambda *a, **k: {"规则": [None, 10, 60, 61, 200]})
    assert decay_sim.detect(draw, 5, 0.0) == {"规则": [decay_sim.HORIZON, 1, 140]}

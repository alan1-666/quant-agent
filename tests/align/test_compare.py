"""三项比对各造出已知的差异，要精确报出是哪一条。"""

import json
from dataclasses import replace

import numpy as np
import polars as pl
import pytest

from research.align import compare as c
from research.align.load import TARGET_WEIGHT, day_range

MIN = c.MINUTE_NS
START, END = 1_767_225_600_000_000_000, 1_767_312_000_000_000_000  # 2026-01-01 整天

# 和 msg.hpp 的 Kline 同一个布局，88 字节
KLINE = np.dtype([
    ("exch_ts", "<i8"), ("recv_ts", "<i8"), ("open_time_ns", "<i8"), ("instrument_id", "<u4"), ("backfill", "<u4"),
    ("open", "<i8"), ("high", "<i8"), ("low", "<i8"), ("close", "<i8"), ("volume", "<i8"), ("liquidity", "<f8"), ("gas_price_wei", "<i8"),
])  # fmt: skip


def kinds(report):
    return [d["kind"] for d in report.diffs]


def test_day_range_is_the_utc_day():
    from datetime import date

    assert day_range(date(2026, 1, 1)) == (START, END)
    assert KLINE.itemsize == 88 and TARGET_WEIGHT.itemsize == 32


# ---- 行情 ----


def lake_day():
    n = np.arange(1440, dtype="<i8")
    return {"open_time_ns": START + n * MIN, "open": 5_000_000 + n, "high": 5_000_100 + n, "low": 4_999_900 + n,
            "close": 5_000_001 + n, "volume": 1_000 + n}  # fmt: skip


def record(lake, instrument=1):
    out = np.zeros(len(lake["open_time_ns"]), KLINE)
    for name, values in lake.items():
        out[name] = values
    out["instrument_id"] = instrument
    return out


def test_identical_bars_match_even_when_mixed_with_other_messages():
    lake = lake_day()
    eth = record(lake, instrument=2)
    eth["close"] += 7
    yesterday = record(lake)[:3]
    yesterday["open_time_ns"] -= c.DAY_NS
    tomorrow = record(lake)[:1]  # 第二天零点那根，录制文件里一定会有
    tomorrow["open_time_ns"] = END
    mixed = np.concatenate([yesterday, eth, record(lake), tomorrow])
    report = c.compare_bars(mixed, lake, 1, START, END)
    assert report.ok and report.diffs == [] and report.summary["recorded"] == 1440
    # polars 表也收
    tables = (pl.DataFrame({n: mixed[n] for n in KLINE.names}), pl.DataFrame(lake))
    assert c.compare_bars(*tables, 1, START, END).ok


def test_every_kind_of_bar_difference_is_named():
    lake = lake_day()
    rec = record(lake)
    rec["close"][100] += 1  # 差最小的一个单位
    rec["volume"][100] -= 1
    rec["backfill"][300] = 1
    odd = rec[:1].copy()
    odd["open_time_ns"] = START + 500 * MIN + 1  # 不在整分钟上
    swapped = rec[[701, 700]]
    rec = np.concatenate([rec[:200], rec[201:301], rec[300:501], odd, rec[501:700], swapped, rec[702:]])  # fmt: skip
    report = c.compare_bars(rec, lake, 1, START, END)
    at = lambda i: START + i * MIN  # noqa: E731
    assert not report.ok
    assert report.diffs == [
        {"kind": "value", "open_time_ns": at(100), "backfill": 0, "field": "close", "recorded": 5_000_102, "lake": 5_000_101},
        {"kind": "value", "open_time_ns": at(100), "backfill": 0, "field": "volume", "recorded": 1_099, "lake": 1_100},
        {"kind": "not_recorded", "open_time_ns": at(200)},
        {"kind": "duplicate", "open_time_ns": at(300), "backfill": 1},
        {"kind": "not_in_lake", "open_time_ns": at(500) + 1, "backfill": 0},
        {"kind": "out_of_order", "open_time_ns": at(700), "backfill": 0, "after_ns": at(701)},
    ]  # fmt: skip
    assert report.summary["kinds"] == {"value": 2, "not_recorded": 1, "duplicate": 1, "not_in_lake": 1, "out_of_order": 1}  # fmt: skip


def test_an_incomplete_lake_cannot_be_the_reference():
    lake = lake_day()
    short = {k: np.delete(v, 10) for k, v in lake.items()}
    with pytest.raises(c.AlignError, match="应有 1440 根，实际 1439 根"):
        c.compare_bars(record(short), short, 1, START, END)
    with pytest.raises(c.AlignError, match="整数"):
        c.compare_bars(record(lake), lake | {"close": lake["close"] / 100}, 1, START, END)


# ---- 目标仓位 ----


def replay_of(*calls):
    """calls：(第几分钟收盘, 第几次启动, 是否预热, [(品种, 权重)…] 或 None 表示策略出错)。"""
    rows = [(START + m * MIN, i, w) for m, _, _, legs in calls for i, w in legs or []]
    return (
        {
            "ts_ns": np.array([START + m * MIN for m, *_ in calls], "<i8"),
            "boot": np.array([b for _, b, _, _ in calls], "<i8"),
            "warmup": np.array([w for _, _, w, _ in calls], "<i8"),
            "n_targets": np.array([-1 if x is None else len(x) for *_, x in calls], "<i8"),
        },
        {
            "ts_ns": np.array([r[0] for r in rows], "<i8"),
            "instrument_id": np.array([r[1] for r in rows], "<i8"),
            "weight": np.array([r[2] for r in rows], "<f8"),
        },
    )


def core_of(*outputs, strategy=3):
    rows = [(START + m * MIN, strategy, i, k, len(legs), w) for m, legs in outputs for k, (i, w) in enumerate(legs)]  # fmt: skip
    return np.array(rows, TARGET_WEIGHT)


A, B = [(1, 0.5), (2, -0.25)], [(1, 0.1), (2, 0.0)]


def test_targets_match_including_silent_bars_and_other_strategies():
    calls, targets = replay_of((1, 1, 1, []), (2, 1, 0, A), (3, 1, 0, []), (4, 1, 0, B))
    core = core_of((2, A), (4, B))
    other = core_of((2, B), (3, B), strategy=9)
    core = np.concatenate([core[:1], other[:2], core[1:], other[2:]])  # 两个策略的消息交错
    report = c.compare_targets(calls, targets, core, 3)
    assert report.ok and report.summary["calls"] == 3 and report.summary["core_outputs"] == 2


def test_a_target_off_by_the_last_bit_is_pinpointed():
    calls, targets = replay_of((2, 1, 0, A), (3, 1, 0, B))
    core = core_of((2, A), (3, B))
    core["weight"][1] = np.nextafter(-0.25, 0)
    core["weight"][3] = -0.0  # 数值相等，位不同
    report = c.compare_targets(calls, targets, core, 3)
    assert not report.ok and kinds(report) == ["weight", "weight"]
    assert [(d["bar_close_ns"], d["index"], d["core"]["bits"], d["replay"]["bits"]) for d in report.diffs] == [
        (START + 2 * MIN, 1, "bfcfffffffffffff", "bfd0000000000000"),
        (START + 3 * MIN, 1, "8000000000000000", "0000000000000000"),
    ]  # fmt: skip


def test_missing_extra_and_half_sent_targets():
    calls, targets = replay_of((1, 1, 1, []), (2, 1, 0, A), (3, 1, 0, []), (4, 1, 0, None), (5, 2, 0, A), (6, 2, 0, A))  # fmt: skip
    core = core_of((1, A), (3, A), (4, A), (5, A), (6, A), (7, A))[:-2]  # 少了第 2 分钟的
    core = np.concatenate([core[:-1], core_of((7, A))])  # 第 6 分钟只发出一条
    report = c.compare_targets(calls, targets, core, 3)
    got = [(d["kind"], (d["bar_close_ns"] - START) // MIN, d.get("why")) for d in report.diffs]
    assert got == [
        ("not_in_replay", 1, "预热，输出不算"),
        ("not_in_core", 2, None),
        ("not_in_replay", 3, "输出为空，沿用上一次的目标"),
        ("not_in_replay", 4, "策略出错"),
        ("incomplete", 6, None),
        ("not_in_replay", 7, "输入日志里没有这一刻"),
    ]
    assert (report.diffs[4]["got"], report.diffs[4]["want"]) == (1, 2)
    # 只看其中一段
    assert c.compare_targets(calls, targets, core, 3, START + 4 * MIN, START + 5 * MIN).ok


def test_the_same_bar_seen_by_two_boots_is_compared_twice():
    calls, targets = replay_of((2, 1, 0, A), (2, 2, 0, B))
    assert c.compare_targets(calls, targets, core_of((2, A), (2, B)), 3).ok
    # 第一次启动记下输入之后、发出目标之前死了：对不上，但标出它是重启前的最后一条
    calls, targets = replay_of((1, 1, 0, A), (2, 1, 0, A), (3, 2, 0, B))
    (d,) = c.compare_targets(calls, targets, core_of((1, A), (3, B)), 3).diffs
    assert (d["kind"], d["boot"], d["last_before_restart"]) == ("not_in_core", 1, True)


def test_a_boot_that_died_before_sending_is_told_apart_from_the_next_one():
    # 第一次启动处理完第 2 分钟、没发出去就死了；第二次启动又处理同一根，发出去了
    calls, targets = replay_of((1, 1, 0, A), (2, 1, 0, A), (2, 2, 0, B), (3, 2, 0, A))
    (d,) = c.compare_targets(calls, targets, core_of((1, A), (2, B), (3, A)), 3).diffs
    assert (d["kind"], d["bar_close_ns"], d["boot"], d["last_before_restart"]) == ("not_in_core", START + 2 * MIN, 1, True)  # fmt: skip
    # 两次的输出一样，分不出少的是哪次：算前面那次，它后面才有重启
    calls, targets = replay_of((2, 1, 0, A), (2, 2, 0, A))
    (d,) = c.compare_targets(calls, targets, core_of((2, A)), 3).diffs
    assert (d["kind"], d["boot"], d["last_before_restart"]) == ("not_in_core", 1, True)
    # 反过来，第一次发出去了，死的是第二次
    calls, targets = replay_of((2, 1, 0, A), (2, 2, 0, B), (3, 3, 0, A))
    (d,) = c.compare_targets(calls, targets, core_of((2, A), (3, A)), 3).diffs
    assert (d["kind"], d["boot"], d["last_before_restart"]) == ("not_in_core", 2, True)
    # 三次启动只发出两次，其中一次的权重还错了一位：缺的和错的各报一条
    calls, targets = replay_of((2, 1, 0, A), (2, 2, 0, B), (2, 3, 0, A))
    core = core_of((2, B), (2, A))
    core["weight"][3] = np.nextafter(-0.25, 0)
    missing, wrong = c.compare_targets(calls, targets, core, 3).diffs
    assert (missing["kind"], missing["boot"]) == ("not_in_core", 1)
    assert (wrong["kind"], wrong["index"]) == ("weight", 1)
    # core 反而多一条
    calls, targets = replay_of((2, 1, 0, B))
    (d,) = c.compare_targets(calls, targets, core_of((2, A), (2, B)), 3).diffs
    assert (d["kind"], d["why"], d["core"][0]["weight"]) == ("not_in_replay", "同一刻的输出比重放的多", 0.5)  # fmt: skip


def test_a_changing_list_explains_some_differences_and_only_those():
    """品种 2 在第 3 分钟收盘时离开、第 6 分钟开盘时回来。品种 9 没有列进配置，交易进程从不发它。"""
    lists = {2: [[0, START + 3 * MIN], [START + 6 * MIN, None]]}

    def report(replay, core):
        calls, targets = replay_of(*((m, 1, 0, legs) for m, legs in replay))
        return c.compare_targets(calls | {"members": lists}, targets, core_of(*core), 3)

    replay = [
        (2, [(1, 0.5), (2, 0.5), (9, 0.0)]),
        (3, [(1, 0.4), (2, 0.6)]),  # 模块还不知道它走了，交易进程改成 0
        (4, [(1, 0.5), (2, 0.0)]),  # 模块自己归零，那时已经不在名单里，不发
        (5, [(2, 0.0), (9, 0.0)]),  # 去完就空了
        (7, [(1, 0.5), (2, 0.25)]),
        (8, [(1, 0.5), (2, 0.0)]),
    ]
    core = [
        (2, [(1, 0.5), (2, 0.5)]),
        (3, [(1, 0.4), (2, 0.0)]),
        (4, [(1, 0.5)]),
        (6, [(2, 0.0)]),  # 仓位还在，补的 0；重放没有这一次
        (7, [(1, 0.5), (2, 0.25)]),
        (8, [(1, 0.5), (2, 0.0)]),
    ]
    replay.insert(4, (6, []))
    got = report(replay, core)
    assert got.ok, got.diffs
    assert (got.summary["replay_outputs"], got.summary["core_outputs"]) == (5, 5)

    # 在名单里、该平仓的 0 漏发了
    (d,) = report(replay, [*core[:-1], (8, [(1, 0.5)])]).diffs
    assert (d["kind"], d["bar_close_ns"]) == ("count", START + 8 * MIN)
    # 离开的那一刻没平：没提它，之后也没有再补
    (d,) = report(replay, [core[0], (3, [(1, 0.4)]), core[2], *core[4:]]).diffs
    assert (d["kind"], d["bar_close_ns"], d["instrument_id"]) == ("not_closed", START + 3 * MIN, 2)
    # 那一刻没有行情，后来补上了，就不算
    assert report(replay, [core[0], (3, [(1, 0.4)]), *core[2:]]).ok
    # 不在名单里却给了仓位
    (d,) = report(replay, [*core[:2], (4, [(1, 0.5), (2, 0.1)]), *core[3:]]).diffs
    assert (d["kind"], d["bar_close_ns"]) == ("count", START + 4 * MIN)
    # 只发了一半的，去掉几个以后还是一半
    half = core_of(*core)
    half = half[~((half["bar_close_ns"] == START + 3 * MIN) & (half["instrument_id"] == 1))]
    calls, targets = replay_of(*((m, 1, 0, legs) for m, legs in replay))
    assert not c.compare_targets(calls | {"members": lists}, targets, half, 3).ok
    # 成员固定的策略照旧，一个都不去掉
    calls, targets = replay_of((2, 1, 0, [(1, 0.5), (9, 0.0)]))
    assert kinds(c.compare_targets(calls, targets, core_of((2, [(1, 0.5)])), 3)) == ["count"]


def test_a_lost_exit_shows_even_when_the_position_was_opened_on_another_day():
    """日线的策略昨天开仓、今天平：今天的 core 日志里没有这个品种，不能当成「从来没发过它」。"""
    calls, targets = replay_of((1, 1, 0, [(1, 0.5), (2, 0.5)]), (9, 1, 0, [(1, 0.5), (2, 0.0)]))
    today = START + 5 * MIN
    (d,) = c.compare_targets(calls | {"members": {}}, targets, core_of((9, [(1, 0.5)])), 3, today).diffs  # fmt: skip
    assert (d["kind"], d["bar_close_ns"]) == ("count", START + 9 * MIN)


def test_nothing_to_compare_is_not_agreement():
    calls, targets = replay_of((1, 1, 1, []))
    with pytest.raises(c.AlignError, match="一次调用都没有"):
        c.compare_targets(calls, targets, core_of((1, A)), 3)
    calls, _ = replay_of((1, 1, 0, A))
    with pytest.raises(c.AlignError, match="不是同一次重放"):
        c.compare_targets(calls, targets, core_of((1, A)), 3)


# ---- 成交 ----

USD = 100_000_000
INFO = {1: {"id": 1, "price_exp": 2, "qty_exp": 3}}
RULES = {"match_minutes": 5, "max_unmatched": 0.5, "max_price_bp": 5, "max_position_gap": 0.05, "max_fee_bp": 1, "max_return_bp": 20}  # fmt: skip


def book(fills, equity):
    """fills：(开盘后第几分钟, 方向, 价格 raw, 数量 raw, 手续费)；equity：窗口两端的权益（美元）。"""
    names = ("ts_ns", "side", "price", "qty", "fee")
    rows = [(START + m * MIN, *rest) for m, *rest in fills]
    columns = {n: np.array([r[k] for r in rows], "<i8") for k, n in enumerate(names)}
    columns["instrument_id"] = np.ones(len(rows), "<i8")
    return c.Book(columns, {"ts_ns": np.array([START, END]), "equity": np.array(equity) * USD})


# 手算的一天。两边零点前一小时都买了 0.100；资金 1 万美元。
#   模拟盘  00:10 卖 0.050 @ 50100，10:00 买 0.020 @ 51000
#   回测    00:12 卖 0.050 @ 50110，20:00 买 0.020 @ 52000
# 两笔卖单差 2 分钟，配上：模拟盘卖便宜了 10 美元，10 ÷ 50110 = 1.9956 个基点。
# 两笔买单差 10 小时，配不上：落单 1020 + 1040 = 2060，占全部成交 2505 + 1020 + 2505.5 + 1040 = 7070.5 的 29.14%。
# 持仓差：00:10 到 00:12 是 0.050 × 50100 = 2505 美元，10:00 到 20:00 是 0.020 × 51000 = 1020 美元。
#   按时间平均 = (2505 × 2 + 1020 × 600) ÷ (10000 × 1440) = 4.2848%
# 手续费差 1.5 − 1.4 = 0.1 美元 = 0.1 个基点；收益差 50 − 40 = 10 美元 = 10 个基点。
LIVE = [(-60, 1, 5_000_000, 100, USD), (10, -1, 5_010_000, 50, USD), (600, 1, 5_100_000, 20, USD // 2)]  # fmt: skip
BACK = [(-60, 1, 5_000_500, 100, 9 * USD), (12, -1, 5_011_000, 50, USD), (1200, 1, 5_200_000, 20, 4 * USD // 10)]  # fmt: skip


def fills_report(live=LIVE, back=BACK, equity=(10_050, 10_040), **rules):
    return c.compare_fills(book(live, (10_000, equity[0])), book(back, (10_000, equity[1])), INFO, 10_000 * USD, START, END, RULES | rules)  # fmt: skip


def test_fill_deviation_matches_the_hand_calculation():
    report = fills_report()
    s = report.summary
    assert report.ok and report.breaches == []
    assert (s["live_fills"], s["backtest_fills"]) == (2, 2)  # 窗口前的那笔只用来算持仓
    assert s["price_bp"] == pytest.approx(10 / 50110 * 1e4, rel=1e-12)
    assert s["unmatched"] == pytest.approx(2060 / 7070.5, rel=1e-12)
    assert s["position_gap"] == pytest.approx((2505 * 2 + 1020 * 600) / (10_000 * 1440), rel=1e-12)
    assert s["fee_bp"] == pytest.approx(0.1, rel=1e-12)
    assert s["return_bp"] == pytest.approx(10, rel=1e-12)
    assert (s["live_return"], s["backtest_return"]) == (0.005, 0.004)
    # 逐条：两笔落单的，和那段超过 5% 又长过 5 分钟的持仓差；00:10 那 2 分钟不算
    assert report.diffs == [
        {"kind": "only_live", "ts_ns": START + 600 * MIN, "instrument_id": 1, "side": 1, "qty": 20, "price": 5_100_000},
        {"kind": "position", "instrument_id": 1, "ts_ns": START + 600 * MIN, "to_ns": START + 1200 * MIN,
         "gap": 1020 * USD, "live": 70, "backtest": 50},
        {"kind": "only_backtest", "ts_ns": START + 1200 * MIN, "instrument_id": 1, "side": 1, "qty": 20, "price": 5_200_000},
    ]  # fmt: skip


@pytest.mark.parametrize(
    "tighter, metric",
    [
        ({"max_unmatched": 0.29}, "unmatched"),
        ({"max_price_bp": 1.99}, "price_bp"),
        ({"max_position_gap": 0.0428}, "position_gap"),
        ({"max_fee_bp": 0.09}, "fee_bp"),
        ({"max_return_bp": 9.9}, "return_bp"),
    ],
)
def test_each_threshold_trips_on_its_own(tighter, metric):
    report = fills_report(**tighter)
    assert not report.ok
    assert [b["metric"] for b in report.breaches] == [metric]


def test_being_better_than_the_backtest_is_also_a_deviation():
    report = fills_report(live=BACK, back=LIVE, equity=(10_040, 10_100))
    assert report.summary["worse_bp"] == pytest.approx(-10 / 50100 * 1e4)
    assert report.summary["price_bp"] == pytest.approx(10 / 50100 * 1e4)
    assert [b["metric"] for b in report.breaches] == ["return_bp"]


def test_partial_fills_are_paired_piece_by_piece():
    live = [(1, 1, 5_000_000, 30, 0), (2, 1, 5_100_000, 40, 0)]
    back = [(3, 1, 5_000_000, 50, 0), (30, 1, 5_000_000, 20, 0)]
    report = fills_report(live, back, max_price_bp=100)
    # 0.030 对 0.030 不差钱；0.020 对 0.020 差 1000 美元；剩下 0.020 各自落单
    assert report.summary["price_bp"] == pytest.approx(1000 * 0.02 / (50_000 * 0.05) * 1e4)
    assert [(d["kind"], d["qty"]) for d in report.diffs if d["kind"] != "position"] == [
        ("price", 20),
        ("only_live", 20),
        ("only_backtest", 20),
    ]


def test_price_gaps_in_opposite_directions_do_not_cancel():
    # 买贵了 100 个基点，卖也卖贵了 100 个基点：净差是 0，但每一笔都对不上
    back = [(10, 1, 5_000_000, 20, 0), (60, -1, 5_000_000, 20, 0)]
    live = [(m, side, 5_050_000, qty, fee) for m, side, _, qty, fee in back]
    report = fills_report(live, back, equity=(10_000, 10_000))
    assert not report.ok and [b["metric"] for b in report.breaches] == ["price_bp"]
    assert report.summary["price_bp"] == pytest.approx(100) and report.summary["worse_bp"] == 0
    assert [round(d["worse_bp"]) for d in report.diffs] == [100, -100]


def test_the_window_excludes_its_start_and_includes_its_end():
    fills = [(0, 1, 5_000_000, 10, USD), (1440, -1, 5_000_000, 10, 3 * USD)]
    s = fills_report(fills, fills).summary
    assert (s["live_fills"], s["backtest_fills"]) == (1, 1)
    assert (s["live_fee"], s["backtest_fee"]) == (3 * USD, 3 * USD)
    # 同一批成交的下一天：零点那笔已经算在前一天里了，只留下持仓
    after = book(fills, (10_000, 10_000))
    after.equity["ts_ns"] += c.DAY_NS
    s = c.compare_fills(after, after, INFO, USD, END, END + c.DAY_NS, RULES).summary
    assert (s["live_fills"], s["live_fee"]) == (0, 0)


def test_instruments_add_up():
    # 手算：两边各 12 小时没跟上。品种 1 差 0.010 × 50000 = 500 美元，品种 2 差 0.10 × 3000 = 300 美元。
    # 持仓差 = (500 + 300) × 720 ÷ (10000 × 1440) = 4%；落单全部是模拟盘的，手续费 1 + 2 美元 = 3 个基点。
    live = book([(720, 1, 5_000_000, 10, USD), (720, 1, 30_000, 100, 2 * USD)], (10_000, 10_000))
    live.fills["instrument_id"][1] = 2
    info = INFO | {2: {"id": 2, "price_exp": 1, "qty_exp": 3}}
    report = c.compare_fills(live, book([], (10_000, 10_000)), info, 10_000 * USD, START, END, RULES)  # fmt: skip
    s = report.summary
    assert s["position_gap"] == pytest.approx(0.04, rel=1e-12)
    assert s["fee_bp"] == pytest.approx(3, rel=1e-12)
    assert (s["live_fills"], s["backtest_fills"], s["unmatched"]) == (2, 0, 1.0)
    assert [(d["instrument_id"], d["price"]) for d in report.diffs] == [(1, 5_000_000), (2, 30_000)]


def test_a_position_gap_that_changes_size_is_one_run():
    # 模拟盘 10:00 起多 0.020，11:00 又多 0.010，13:00 全部平掉：一段，报最大的那一刻
    live = [(600, 1, 5_000_000, 20, 0), (660, 1, 5_000_000, 10, 0), (780, -1, 5_000_000, 30, 0)]
    runs = [d for d in fills_report(live, []).diffs if d["kind"] == "position"]
    assert runs == [{"kind": "position", "instrument_id": 1, "ts_ns": START + 600 * MIN, "to_ns": START + 780 * MIN,
                     "gap": 1500 * USD, "live": 30, "backtest": 0}]  # fmt: skip


def test_a_day_without_trades_still_compares_equity():
    report = fills_report([], [], equity=(10_000, 10_000))
    assert report.ok and report.summary["live_fills"] == 0 and report.summary["unmatched"] == 0.0


def test_borrowed_prices_are_not_the_market_the_paper_account_saw():
    """ETH 只当信号，两边都没有它的成交，一样要查。"""
    source = {"ETH": "binance_um/ETHUSDT"}

    def run(price_proxy=source, **recorded):
        eth = INFO[1] | {"symbol": "ETH", "price_from": source["ETH"]} | recorded
        back = replace(book(BACK, (1, 1)), price_proxy=price_proxy)
        return c.compare_fills(book(LIVE, (1, 1)), back, INFO | {2: eth}, 10_000 * USD, START, END, RULES)  # fmt: skip

    assert run(recorded_from_ns=START).summary["live_fills"] == 2  # 比对的起点正好从自己录的开始
    with pytest.raises(c.AlignError, match="2026-01-02 起才是自己录的.*最早 2026-01-03"):
        run(recorded_from_ns=START + c.DAY_NS)
    with pytest.raises(c.AlignError, match="整份借自 binance_um/ETHUSDT"):
        run()
    assert run(price_proxy={}).summary["live_fills"] == 2  # 策略没用到 ETH，不关它的事


def test_missing_equity_or_config_stops_the_comparison(tmp_path):
    old = book(LIVE, (10_000, 10_000))
    old.equity["ts_ns"][0] -= 5 * MIN  # 零点前 5 分钟的还能用，再旧一点就不行
    c.compare_fills(old, book(BACK, (1, 1)), INFO, USD, START, END, RULES)
    old.equity["ts_ns"][0] -= 1
    with pytest.raises(c.AlignError, match="模拟盘在 .*没有权益记录"):
        c.compare_fills(old, book(BACK, (1, 1)), INFO, USD, START, END, RULES)
    late = book(LIVE, (10_000, 10_000))
    late.equity["ts_ns"][0] += 10 * MIN  # 零点前没有记录
    with pytest.raises(c.AlignError, match="模拟盘在 .*没有权益记录"):
        c.compare_fills(late, book(BACK, (1, 1)), INFO, USD, START, END, RULES)
    with pytest.raises(c.AlignError, match="refdata 里没有品种 1"):
        c.compare_fills(late, late, {}, USD, START, END, RULES)

    path = tmp_path / "research.json"
    path.write_text(json.dumps({"align": {k: v for k, v in RULES.items() if k != "max_fee_bp"}}))
    with pytest.raises(c.AlignError, match="缺 max_fee_bp"):
        c.load_rules(path)
    path.write_text(json.dumps({"align": RULES}))
    assert c.load_rules(path) == RULES

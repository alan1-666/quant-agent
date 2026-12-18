from datetime import UTC, datetime
from decimal import Decimal as D

from research.poly.arb import NO, YES
from research.poly.book import Book
from research.poly.engine import Engine, build_combos

TS = datetime(2026, 12, 18, tzinfo=UTC)


def set_book(b: Book, bids=(), asks=()) -> None:
    b.reset(
        {
            "bids": [{"price": p, "size": s} for p, s in bids],
            "asks": [{"price": p, "size": s} for p, s in asks],
        }
    )


class FakeSink:
    def __init__(self):
        self.events = []

    def opened(self, ts, combo, plan, books):
        self.events.append(
            ("opened", combo.key, len(combo.legs), combo.payout, plan.units, plan.profit)
        )
        return len(self.events)

    def closed(self, opp_id, ts, reason, peak):
        self.events.append(("closed", opp_id, reason, peak))

    def simulated(self, opp_id, ts, matched, profit, note):
        self.events.append(("sim", opp_id, matched, profit, note))


def yes_engine():
    """两个选项、选项齐全的事件，只看 yes_all。"""
    books = {"a": Book(), "b": Book()}
    sink = FakeSink()
    engine = Engine(books, sink)
    combos = [
        c
        for c in build_combos([("e", "a", D(0), True, False), ("e", "b", D(0), True, False)])
        if c.kind == "yes_all"
    ]
    engine.set_combos(combos)
    return engine, books, sink


def test_build_combos_rules():
    rows = [
        ("full", "a", D(0), True, False),
        ("full", "b", D("0.05"), True, False),
        ("aug", "c", D(0), True, True),
        ("aug", "d", D(0), True, True),
        ("partial", "e", D(0), True, False),
        ("partial", "f", D(0), True, False),
        ("partial", "g", D(0), False, False),  # 有一个选项现在买不了
        ("nofee", "h", D(0), True, False),
        ("nofee", "i", None, True, False),  # 费率公式不标准，排除后只剩一条腿
    ]
    combos = {c.key: c for c in build_combos(rows)}
    assert set(combos) == {"no:full", "yes:full", "no:aug", "no:partial"}
    assert combos["no:full"].payout == 1 and [leg.side for leg in combos["no:full"].legs] == [
        NO,
        NO,
    ]
    assert combos["yes:full"].payout == 1 and [
        (leg.side, leg.fee) for leg in combos["yes:full"].legs
    ] == [(YES, D(0)), (YES, D("0.05"))]
    assert len(combos["no:partial"].legs) == 2


def test_opportunity_opens_once_tracks_peak_and_closes_when_gone():
    engine, books, sink = yes_engine()
    set_book(books["a"], asks=[("0.40", "100")])
    engine.tick(0.0, TS)
    assert sink.events == []  # b 还没同步，不算
    set_book(books["b"], asks=[("0.50", "100")])
    engine.on_change("b", books["b"])
    engine.tick(1.0, TS)
    assert sink.events == [("opened", "yes:e", 2, D(1), D(100), D("10.00"))]
    set_book(books["b"], asks=[("0.45", "100")])
    engine.on_change("b", books["b"])
    engine.tick(2.0, TS)
    assert len(sink.events) == 1  # 还开着，不重复记
    set_book(books["b"], asks=[("0.70", "100")])
    engine.on_change("b", books["b"])
    engine.tick(3.0, TS)
    assert sink.events[-1] == ("closed", 1, "gone", D("15.00"))


def test_too_small_to_record():
    engine, books, sink = yes_engine()
    set_book(books["a"], asks=[("0.40", "4")])
    set_book(books["b"], asks=[("0.50", "4")])  # 只有 4 份，不到最小下单量
    engine.tick(0.0, TS)
    set_book(books["a"], asks=[("0.499", "50")])
    set_book(books["b"], asks=[("0.50", "50")])  # 利润 0.05 美元，不到门槛
    engine.on_change("a", books["a"])
    engine.tick(1.0, TS)
    assert sink.events == []


def run_fill(later_b_asks):
    engine, books, sink = yes_engine()
    set_book(books["a"], bids=[("0.38", "1000")], asks=[("0.40", "100")])
    set_book(books["b"], asks=[("0.50", "100")])
    engine.tick(0.0, TS)  # 计划：各买 100 份，限价 0.40 和 0.50
    set_book(books["b"], asks=later_b_asks)
    engine.tick(4.9, TS)
    assert not [e for e in sink.events if e[0] == "sim"]  # 还没到 5 秒
    engine.tick(5.0, TS)
    engine.tick(10.0, TS)
    sims = [e for e in sink.events if e[0] == "sim"]
    assert len(sims) == 1
    return sims[0]


def test_simulated_fill_when_the_book_is_unchanged():
    assert run_fill([("0.50", "100")]) == ("sim", 1, D(100), D("10.00"), "full")


def test_simulated_fill_when_one_leg_only_partly_fills():
    # a 买到 100 份花 40，b 只买到 30 份花 15。配成 30 份，收回 30。
    # 多出的 70 份 a 再过 5 秒按 0.38 卖掉，收回 26.6。利润 = 30 − 55 + 26.6
    assert run_fill([("0.50", "30"), ("0.60", "100")]) == ("sim", 1, D(30), D("1.6"), "legged")


def test_simulated_fill_when_one_leg_is_gone_entirely():
    # a 买到 100 份花 40，b 一份没买到。100 份 a 按 0.38 卖掉收回 38，亏 2
    assert run_fill([("0.60", "100")]) == ("sim", 1, D(0), D("-2.00"), "legged")


def test_missed_when_every_leg_is_gone():
    engine, books, sink = yes_engine()
    set_book(books["a"], asks=[("0.40", "100")])
    set_book(books["b"], asks=[("0.50", "100")])
    engine.tick(0.0, TS)
    set_book(books["a"], asks=[("0.60", "100")])
    set_book(books["b"], asks=[("0.60", "100")])
    engine.on_change("a", books["a"])
    engine.tick(5.0, TS)
    assert ("closed", 1, "gone", D("10.00")) in sink.events
    assert ("sim", 1, D(0), D(0), "missed") in sink.events


def test_desync_closes_the_opportunity_and_voids_the_simulation():
    engine, books, sink = yes_engine()
    set_book(books["a"], asks=[("0.40", "100")])
    set_book(books["b"], asks=[("0.50", "100")])
    engine.tick(0.0, TS)
    books["b"].synced = False  # 断线或跳号时没有变化通知
    engine.tick(1.0, TS)
    assert sink.events[-1] == ("closed", 1, "desync", D("10.00"))
    engine.tick(5.0, TS)
    assert sink.events[-1] == ("sim", 1, None, None, "desync")


def test_no_all_drops_legs_nobody_bids_on_and_lowers_the_floor():
    books = {t: Book() for t in "abc"}
    sink = FakeSink()
    engine = Engine(books, sink)
    engine.set_combos([c for c in build_combos([("e", t, D(0), True, True) for t in "abc"])])
    set_book(books["a"], bids=[("0.60", "10")])
    set_book(books["b"], bids=[("0.55", "10")])
    set_book(books["c"])  # 没人出价买 c，它的对手代币就没得买
    engine.tick(0.0, TS)
    # 剩两条腿：对手代币卖价 0.40 + 0.45 = 0.85，保底 1，10 份赚 1.5
    assert sink.events == [("opened", "no:e", 2, D(1), D(10), D("1.50"))]

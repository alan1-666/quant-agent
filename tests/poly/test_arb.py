from decimal import Decimal as D

from research.poly import arb
from research.poly.arb import NO, YES, Combo, Leg
from research.poly.book import Book


def book(bids=(), asks=()) -> Book:
    b = Book()
    b.reset(
        {
            "bids": [{"price": p, "size": s} for p, s in bids],
            "asks": [{"price": p, "size": s} for p, s in asks],
        }
    )
    return b


def combo(legs, payout="1"):
    return Combo("k", "test", "e", tuple(legs), D(payout))


def test_no_side_is_the_mirror_of_the_yes_book():
    b = book(bids=[("0.40", "10"), ("0.38", "5")], asks=[("0.45", "7")])
    assert arb.asks(b, NO) == [(D("0.60"), D("10")), (D("0.62"), D("5"))]
    assert arb.bids(b, NO) == [(D("0.55"), D("7"))]
    assert arb.asks(b, YES) == [(D("0.45"), D("7"))]
    assert arb.bids(b, YES) == [(D("0.40"), D("10")), (D("0.38"), D("5"))]


def test_fee_matches_the_official_table():
    # 官方费率表：费率 0.05，100 份、价格 0.50，收 1.25 美元；价格 0.30 和 0.70 都收 1.05 美元
    assert 100 * arb.fee_per_share(D("0.5"), D("0.05")) == D("1.25")
    assert 100 * arb.fee_per_share(D("0.3"), D("0.05")) == D("1.05")
    assert 100 * arb.fee_per_share(D("0.7"), D("0.05")) == D("1.05")


def test_plan_walks_the_depth_until_the_next_unit_stops_paying():
    books = {
        "a": book(asks=[("0.40", "100"), ("0.45", "50")]),
        "b": book(asks=[("0.50", "80"), ("0.58", "100")]),
    }
    plan = arb.make_plan(combo([Leg("a", YES, D(0)), Leg("b", YES, D(0))]), books)
    # 先 80 份，每份 0.40 + 0.50；再 20 份，每份 0.40 + 0.58；之后 0.45 + 0.58 > 1，停
    assert plan.units == 100
    assert plan.cost == D("91.6")
    assert plan.profit == D("8.4")
    assert plan.limits == (D("0.40"), D("0.58"))


def test_fee_can_turn_an_apparent_opportunity_into_none():
    books = {"a": book(asks=[("0.50", "100")]), "b": book(asks=[("0.48", "100")])}
    free = arb.make_plan(combo([Leg("a", YES, D(0)), Leg("b", YES, D(0))]), books)
    assert free.profit == D("2.00")
    # 费率 0.05：0.5 那条每份收 0.0125，0.48 那条收 0.01248，合计成本 1.00498 > 1
    assert arb.make_plan(combo([Leg("a", YES, D("0.05")), Leg("b", YES, D("0.05"))]), books) is None
    # 费率 0.01：每份成本 0.98 + 0.0025 + 0.002496 = 0.984996
    cheap = arb.make_plan(combo([Leg("a", YES, D("0.01")), Leg("b", YES, D("0.01"))]), books)
    assert cheap.cost == D("98.4996") and cheap.profit == D("1.5004")


def test_buying_no_on_every_mutually_exclusive_outcome():
    # 三个互斥选项的买一价 0.5、0.4、0.3，对手代币卖价 0.5、0.6、0.7，共 1.8；至多一个成立，保底收回 2
    books = {
        "a": book(bids=[("0.5", "30")]),
        "b": book(bids=[("0.4", "20")]),
        "c": book(bids=[("0.3", "50")]),
    }
    plan = arb.make_plan(combo([Leg(t, NO, D(0)) for t in "abc"], payout="2"), books)
    assert plan.units == 20 and plan.cost == D("36.0") and plan.profit == D("4.0")


def test_no_plan_when_a_leg_has_nothing_to_buy_or_prices_do_not_cross():
    legs = [Leg("a", YES, D(0)), Leg("b", YES, D(0))]
    assert arb.make_plan(combo(legs), {"a": book(asks=[("0.4", "1")]), "b": book()}) is None
    assert (
        arb.make_plan(combo(legs), {"a": book(asks=[("0.5", "1")]), "b": book(asks=[("0.5", "1")])})
        is None
    )


def test_fill_respects_the_limit_and_unwind_sells_into_bids():
    leg = Leg("a", YES, D(0))
    b = book(
        bids=[("0.38", "10"), ("0.35", "100")],
        asks=[("0.40", "30"), ("0.42", "30"), ("0.50", "100")],
    )
    assert arb.fill(leg, b, D(100), D("0.42")) == (D(60), D("24.6"))  # 30×0.40 + 30×0.42
    assert arb.fill(leg, b, D(40), D("0.42")) == (D(40), D("16.2"))  # 30×0.40 + 10×0.42
    assert arb.fill(leg, b, D(40), D("0.39")) == (D(0), D(0))
    assert arb.unwind(leg, b, D(20)) == D("7.3")  # 10×0.38 + 10×0.35
    assert arb.unwind(leg, book(), D(20)) == D(0)  # 没人接，按 0 算
    assert arb.unwind(Leg("a", YES, D("0.05")), b, D(10)) == D("3.8") - 10 * D("0.05") * D(
        "0.38"
    ) * D("0.62")


def test_pair_sides_matches_the_three_examples_in_the_design_doc():
    every = {(True, True), (True, False), (False, True), (False, False)}
    assert arb.pair_sides(every - {(True, False)}) == [(NO, YES)]  # A 成立则 B 必然成立
    assert arb.pair_sides(every - {(True, True)}) == [(NO, NO)]  # 不可能同时成立
    assert arb.pair_sides(every - {(False, False)}) == [(YES, YES)]  # 至少一个成立
    assert arb.pair_sides(every) == []  # 没有关系就没有保底
    assert arb.pair_sides({(True, True), (False, False)}) == [(YES, NO), (NO, YES)]  # 等价

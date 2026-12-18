from datetime import UTC, datetime
from decimal import Decimal as D

import pytest

from research.poly.arb import NO, YES
from research.poly.ladders import build_ladders, parse_deadline, parse_price


def end(y, m, d):
    """入参是 UTC 日期。平台把截止时间写成美东前一天的 23:59，换成 UTC 是 04:59（夏令时 03:59）。"""
    from datetime import timedelta
    from zoneinfo import ZoneInfo

    local = datetime(y, m, d, 23, 59, tzinfo=ZoneInfo("America/New_York")) - timedelta(days=1)
    return local.astimezone(UTC)


@pytest.mark.parametrize(
    ("title", "expected"),
    [
        ("↑ 1.50", ("up", D("1.50"))),
        ("↓$800B", ("down", D("800000000000"))),
        ("↑$3.0T", ("up", D("3.0") * 10**12)),
        ("Above $17.00", ("up", D("17.00"))),
        ("Below 13", ("down", D("13"))),
        ("↑ 110,000", ("up", D("110000"))),
        ("34%", None),  # 方向不明
        ("Spread -16.5", None),
        ("March 31, 2027", None),
        ("", None),
    ],
)
def test_parse_price(title, expected):
    assert parse_price(title) == expected


def test_parse_deadline_requires_title_and_end_date_to_agree():
    assert parse_deadline("December 31, 2026", end(2027, 1, 1)) == end(2027, 1, 1)
    assert parse_deadline("December 31", end(2027, 1, 1)) == end(
        2027, 1, 1
    )  # 没写年份，以截止时间为准
    assert parse_deadline("December 31, 2027", end(2027, 1, 1)) is None  # 年份对不上
    assert parse_deadline("March 31, 2027", end(2027, 1, 1)) is None  # 日期对不上
    assert parse_deadline("March 31, 2027", None) is None
    assert parse_deadline("Jensen Huang", end(2027, 1, 1)) is None


def row(event, title, id, item, deadline, fee=D(0)):
    return (event, title, id, item, f"t{id}", fee, deadline)


def test_date_ladder_earlier_deadline_implies_later():
    title = "Cuban regime falls by...?"
    rows = [
        row("e", title, 2, "June 30, 2027", end(2027, 7, 1)),
        row("e", title, 1, "December 31, 2026", end(2027, 1, 1)),
        row("e", title, 3, "December 31, 2027", end(2028, 1, 1)),
    ]
    combos = build_ladders(rows)
    assert [c.key for c in combos] == [
        "date_ladder:e:1>2",
        "date_ladder:e:1>3",
        "date_ladder:e:2>3",
    ]
    first = combos[0]
    # 「2026 年底前发生」成立，则「2027 年 6 月底前发生」必然成立：买前者的不会发生、后者的会发生
    assert [(leg.token, leg.side) for leg in first.legs] == [("t1", NO), ("t2", YES)]
    assert first.payout == 1 and first.kind == "date_ladder"


def test_date_ladder_drops_rungs_that_do_not_check_out():
    title = "Erdoğan out by...?"
    rows = [
        row("e", title, 1, "December 31, 2026", end(2027, 1, 1)),
        row("e", title, 2, "December 31, 2027", end(2028, 1, 1)),
        row("e", title, 3, "June 30, 2027", end(2028, 1, 1)),  # 标题和截止时间对不上，丢掉
        row("e", title, 4, "March 31, 2027", end(2027, 4, 1), fee=None),  # 费率不明，丢掉
    ]
    assert [c.key for c in build_ladders(rows)] == ["date_ladder:e:1>2"]
    same_day = [
        row("x", title, 1, "December 31", end(2027, 1, 1)),
        row("x", title, 2, "December 31", end(2027, 1, 1)),
    ]
    assert build_ladders(same_day) == []  # 两个选项同一天，分不出强弱
    assert (
        build_ladders(
            [
                row("y", "Who wins?", 1, "December 31", end(2027, 1, 1)),
                row("y", "Who wins?", 2, "June 30, 2027", end(2027, 7, 1)),
            ]
        )
        == []
    )


def test_price_ladder_up_and_down_are_separate_and_ordered_strong_to_weak():
    title = "Will Anthropic's valuation hit __ by December 31?"
    d = end(2027, 1, 1)
    rows = [
        row("e", title, 1, "↑$2.0T", d),
        row("e", title, 2, "↑$3.0T", d),
        row("e", title, 3, "↓$800B", d),
        row("e", title, 4, "↓$700B", d),
        row("e", title, 5, "Something else", d),
    ]
    combos = {c.key: c for c in build_ladders(rows)}
    # 涨到 3 万亿必然涨到过 2 万亿；跌到 7000 亿必然跌到过 8000 亿
    assert set(combos) == {"price_ladder:e:2>1", "price_ladder:e:4>3"}
    assert [(leg.token, leg.side) for leg in combos["price_ladder:e:2>1"].legs] == [
        ("t2", NO),
        ("t1", YES),
    ]
    assert [(leg.token, leg.side) for leg in combos["price_ladder:e:4>3"].legs] == [
        ("t4", NO),
        ("t3", YES),
    ]


def test_price_ladder_needs_one_shared_deadline_and_distinct_levels():
    assert (
        build_ladders(
            [
                row("e", "XRP", 1, "↑ 1.50", end(2026, 12, 21)),
                row("e", "XRP", 2, "↑ 1.40", end(2026, 12, 28)),
            ]
        )
        == []
    )
    assert (
        build_ladders(
            [
                row("e", "XRP", 1, "↑ 1.50", end(2026, 12, 21)),
                row("e", "XRP", 2, "↑ 1.50", end(2026, 12, 21)),
            ]
        )
        == []
    )
    assert build_ladders([row("e", "XRP", 1, "↑ 1.50", end(2026, 12, 21))]) == []

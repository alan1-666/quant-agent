import json
from datetime import UTC, date, datetime
from pathlib import Path

import pytest

from research.stocks.sessions import HOURS, sessions

# 2026-12-26 从币安 /fapi/v1/tradingSchedule 取的真实返回，跨着圣诞和元旦
REAL = json.loads((Path(__file__).parent / "trading_schedule.json").read_text())["marketSchedules"]


def utc(ms: int) -> str:
    return datetime.fromtimestamp(ms / 1000, UTC).strftime("%m-%d %H:%M")


def regular(market: str, day: date) -> list[tuple[str, str]]:
    return [(utc(a), utc(b)) for a, b, kind in sessions(market, day, day) if kind == "REGULAR"]


@pytest.mark.parametrize("market", HOURS)
def test_it_matches_what_binance_publishes_segment_by_segment(market):
    first = date(2026, 12, 17 if market == "EQUITY" else 18)  # 接口从当地这一天给起
    mine = sessions(market, first, date(2026, 12, 31))
    theirs = [(s["startTime"], s["endTime"], s["type"]) for s in REAL[market]["sessions"]]
    assert len(mine) >= 15
    assert mine == [s for s in theirs if mine[0][0] <= s[0] and s[1] <= mine[-1][1]]


def test_daylight_saving_moves_the_close():
    assert regular("EQUITY", date(2026, 3, 6)) == [("03-06 14:30", "03-06 21:00")]
    assert regular("EQUITY", date(2026, 3, 9)) == [("03-09 13:30", "03-09 20:00")]
    assert regular("EQUITY", date(2026, 11, 2)) == [("11-02 14:30", "11-02 21:00")]


def test_short_late_and_closed_days():
    assert regular("EQUITY", date(2026, 11, 27)) == [("11-27 14:30", "11-27 18:00")]  # 感恩节次日
    assert regular("HK_EQUITY", date(2026, 2, 16)) == [
        ("02-16 01:30", "02-16 04:00")
    ]  # 除夕只开上午
    assert regular("KR_EQUITY", date(2026, 11, 19)) == [("11-19 01:00", "11-19 07:20")]  # 高考日
    # 地方选举、制宪节、台风：公开的假日页上漏了的，或者事先不可能知道的
    for market, day in (("KR_EQUITY", (6, 3)), ("KR_EQUITY", (7, 17)), ("TW_EQUITY", (7, 10))):
        assert sessions(market, date(2026, *day), date(2026, *day)) == []


def test_no_overnight_session_before_a_holiday():
    got = sessions("EQUITY", date(2026, 11, 25), date(2026, 11, 27))
    assert [(utc(a), kind) for a, _, kind in got][3:6] == [
        ("11-25 21:00", "AFTER_MARKET"),
        ("11-26 01:00", "NO_TRADING"),  # 感恩节前一晚没有夜盘，当晚才有
        ("11-27 01:00", "OVERNIGHT"),
    ]


def test_years_without_a_table_are_refused():
    with pytest.raises(ValueError, match="2026-12-31"):
        sessions("EQUITY", date(2026, 12, 30), date(2027, 1, 2))

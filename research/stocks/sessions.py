"""正股什么时候开市。按 config/holidays.json 推出 2026 年的时段，分法和币安的 tradingSchedule 接口一样。

币安的接口只给前后一周左右，从 2026-12-26 起每天存一份（research.data.books）。那之前的用这里推的。
"""

import json
from datetime import date, datetime, time, timedelta
from pathlib import Path
from zoneinfo import ZoneInfo

CONFIG = Path(__file__).parents[2] / "config" / "holidays.json"

# 当地时间。收盘按币安的写法：韩股、A 股、台股都算到收盘集合竞价之前
HOURS = {
    "EQUITY": ("America/New_York", [("PRE_MARKET", "04:00", "09:30"), ("REGULAR", "09:30", "16:00"), ("AFTER_MARKET", "16:00", "20:00")]),
    "KR_EQUITY": ("Asia/Seoul", [("REGULAR", "09:00", "15:20")]),
    "HK_EQUITY": ("Asia/Hong_Kong", [("REGULAR", "09:30", "12:00"), ("REGULAR", "13:00", "16:00")]),
    "CN_EQUITY": ("Asia/Shanghai", [("REGULAR", "09:30", "11:30"), ("REGULAR", "13:00", "14:57")]),
    "TW_EQUITY": ("Asia/Taipei", [("REGULAR", "09:00", "13:25")]),
}  # fmt: skip


def sessions(market: str, first: date, last: date) -> list[tuple[int, int, str]]:
    """first 到 last（当地日期，两头都含）的 (起, 止, 类型)，UTC 毫秒，首尾相接，没开市的是 NO_TRADING。"""
    book = json.loads(CONFIG.read_text(encoding="utf-8"))
    if not book["from"] <= first.isoformat() <= last.isoformat() <= book["to"]:
        raise ValueError(f"假日表只有 {book['from']} 到 {book['to']}，查不了 {first} 到 {last}")
    zone, usual = HOURS[market]
    closed, special = book[market]["closed"], book[market]["hours"]

    def at(day: date, clock: str) -> int:
        local = datetime.combine(day, time.fromisoformat(clock), ZoneInfo(zone))
        return int(local.timestamp() * 1000)

    out: list[tuple[int, int, str]] = []

    def add(start: int, end: int, kind: str) -> None:
        if out and out[-1][1] < start:
            out.append((out[-1][1], start, "NO_TRADING"))
        out.append((start, end, kind))

    for n in range((last - first).days + 1):
        day = first + timedelta(n)
        if day.weekday() >= 5 or day.isoformat() in closed:
            continue
        if market == "EQUITY":  # 夜盘算在第二天头上：周五晚上和假日前一晚没有
            add(at(day - timedelta(1), "20:00"), at(day, "04:00"), "OVERNIGHT")
        for kind, start, end in special.get(day.isoformat(), usual):
            add(at(day, start), at(day, end), kind)
    return out

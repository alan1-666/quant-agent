"""同一事件里的梯子：一个选项成立，另一个必然成立。不用模型，按标题的固定格式识别。

识别不了、或者有任何对不上的地方就跳过，宁可漏掉也不猜。
"""

import re
from collections import defaultdict
from datetime import datetime
from decimal import Decimal, InvalidOperation
from zoneinfo import ZoneInfo

from .arb import NO, YES, Combo, Leg

EASTERN = ZoneInfo("America/New_York")  # 平台的截止时间按美东时间写
MAX_RUNGS = 20
UNITS = {"": 1, "K": 10**3, "M": 10**6, "B": 10**9, "T": 10**12}

BY_EVENT = re.compile(r"\bby\s*\.\.\.\s*\?\s*$", re.I)
PRICE = re.compile(r"^(↑|↓|Above|Below)\s*\$?\s*([\d,]+(?:\.\d+)?)\s*([KMBT]?)\s*$", re.I)
MONTHS = {m: i for i, m in enumerate(
    ["january", "february", "march", "april", "may", "june", "july",
     "august", "september", "october", "november", "december"], 1)}  # fmt: skip
DATE = re.compile(r"^([A-Za-z]+)\s+(\d{1,2})(?:,\s*(\d{4}))?$")


def parse_price(title: str) -> tuple[str, Decimal] | None:
    """'↑ 1.50' → ('up', 1.50)；'↓$800B' → ('down', 8e11)；'Above $17.00' → ('up', 17)。"""
    m = PRICE.match(title.strip())
    if not m:
        return None
    try:
        value = Decimal(m.group(2).replace(",", "")) * UNITS[m.group(3).upper()]
    except InvalidOperation:
        return None
    return ("up" if m.group(1).lower() in ("↑", "above") else "down"), value


def parse_deadline(title: str, end: datetime | None) -> datetime | None:
    """选项标题里的日期必须和盘口的截止时间是同一天（美东），两边互相印证才用。"""
    m = DATE.match(title.strip())
    if not m or end is None or m.group(1).lower() not in MONTHS:
        return None
    local = end.astimezone(EASTERN)
    same_day = (local.month, local.day) == (MONTHS[m.group(1).lower()], int(m.group(2)))
    same_year = m.group(3) is None or int(m.group(3)) == local.year
    return end if same_day and same_year else None


def _pairs(event_id: str, kind: str, rungs: list[tuple]) -> list[Combo]:
    """rungs 按「强 → 弱」排好：前面的成立，后面的必然成立。

    对任意一对（强 i，弱 j）：买 i 的「不会发生」和 j 的「会发生」，两者至少有一个赢，保底收回 1。
    """
    combos = []
    for i, (id_i, token_i, fee_i) in enumerate(rungs):
        for id_j, token_j, fee_j in rungs[i + 1 :]:
            legs = (Leg(token_i, NO, fee_i), Leg(token_j, YES, fee_j))
            combos.append(
                Combo(f"{kind}:{event_id}:{id_i}>{id_j}", kind, event_id, legs, Decimal(1))
            )
    return combos


def build_ladders(rows: list[tuple]) -> list[Combo]:
    """rows：(事件, 事件标题, 盘口, 选项标题, 代币, 费率, 截止时间)，只含能交易的普通盘口。"""
    events: dict[str, list[tuple]] = defaultdict(list)
    for row in rows:
        if row[5] is not None:  # 费率公式不标准的不要
            events[row[0]].append(row)
    combos: list[Combo] = []
    for event_id, members in events.items():
        title = members[0][1] or ""
        if BY_EVENT.search(title):
            dated = [(parse_deadline(m[3] or "", m[6]), m) for m in members]
            dated = sorted(((d, m) for d, m in dated if d), key=lambda x: x[0])
            if 2 <= len(dated) <= MAX_RUNGS and len({d for d, _ in dated}) == len(dated):
                combos += _pairs(event_id, "date_ladder", [(m[2], m[4], m[5]) for _, m in dated])
            continue
        for direction in ("up", "down"):
            priced = [(parse_price(m[3] or ""), m) for m in members]
            priced = [(p[1], m) for p, m in priced if p and p[0] == direction]
            same_deadline = len({m[6] for _, m in priced}) == 1
            distinct = len({v for v, _ in priced}) == len(priced)
            if not (2 <= len(priced) <= MAX_RUNGS and same_deadline and distinct):
                continue
            # 触及更高的价必然触及过更低的；跌到更低必然跌到过更高的
            priced.sort(key=lambda x: x[0], reverse=direction == "up")
            combos += _pairs(event_id, "price_ladder", [(m[2], m[4], m[5]) for _, m in priced])
    return combos

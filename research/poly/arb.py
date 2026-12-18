"""套利机会的计算：纯函数，不碰网络和数据库。

一个组合（Combo）是「每条腿各买同样份数」的一篮子代币，外加一个保底：
不管结果如何，每份篮子结算时至少收回 payout 美元。成本低于保底就是机会。
"""

from dataclasses import dataclass
from decimal import Decimal
from itertools import product

from .book import Book

YES, NO = "YES", "NO"
Level = tuple[Decimal, Decimal]  # (价, 量)


@dataclass(frozen=True)
class Leg:
    token: str  # 盘口的第一个代币，也就是我们订阅的那个
    side: str  # 买它本身（YES）还是买它的对手代币（NO）
    fee: Decimal


@dataclass(frozen=True)
class Combo:
    key: str
    kind: str
    event_id: str | None
    legs: tuple[Leg, ...]
    payout: Decimal


@dataclass(frozen=True)
class Plan:
    units: Decimal  # 每条腿买多少份
    cost: Decimal  # 总成本，含手续费
    profit: Decimal  # units × payout − cost
    limits: tuple[Decimal, ...]  # 每条腿吃到的最差价，下单时的限价


def asks(book: Book, side: str) -> list[Level]:
    """能买到的挂单，最便宜的在前。对手代币的卖盘是本代币买盘的镜像。"""
    if side == YES:
        return sorted(book.asks.items())
    return [(1 - p, s) for p, s in sorted(book.bids.items(), reverse=True)]


def bids(book: Book, side: str) -> list[Level]:
    """能卖出的挂单，最贵的在前。"""
    if side == YES:
        return sorted(book.bids.items(), reverse=True)
    return [(1 - p, s) for p, s in sorted(book.asks.items())]


def fee_per_share(price: Decimal, rate: Decimal) -> Decimal:
    """吃单费，官方公式：费率 × p × (1 − p)，按美元收。"""
    return rate * price * (1 - price)


def make_plan(combo: Combo, books: dict[str, Book]) -> Plan | None:
    """沿着各条腿的卖盘一档一档往上吃，直到再买一份篮子不赚钱为止。"""
    ladders = [asks(books[leg.token], leg.side) for leg in combo.legs]
    if any(not ladder for ladder in ladders):
        return None
    n = len(ladders)
    index = [0] * n
    left = [ladder[0][1] for ladder in ladders]
    limits = [ladder[0][0] for ladder in ladders]
    units = cost = Decimal(0)
    while True:
        prices = [ladders[i][index[i]][0] for i in range(n)]
        marginal = sum(
            p + fee_per_share(p, leg.fee) for p, leg in zip(prices, combo.legs, strict=True)
        )
        if marginal >= combo.payout:
            break
        take = min(left)
        units += take
        cost += take * marginal
        limits = prices
        exhausted = False
        for i in range(n):
            left[i] -= take
            if left[i] == 0:
                index[i] += 1
                if index[i] == len(ladders[i]):
                    exhausted = True
                else:
                    left[i] = ladders[i][index[i]][1]
        if exhausted:
            break
    if units == 0:
        return None
    return Plan(units, cost, units * combo.payout - cost, tuple(limits))


def fill(leg: Leg, book: Book, units: Decimal, limit: Decimal) -> tuple[Decimal, Decimal]:
    """按限价买最多 units 份，返回 (买到的份数, 花的钱含手续费)。"""
    got = spent = Decimal(0)
    for price, size in asks(book, leg.side):
        if price > limit or got == units:
            break
        take = min(size, units - got)
        got += take
        spent += take * (price + fee_per_share(price, leg.fee))
    return got, spent


def unwind(leg: Leg, book: Book, units: Decimal) -> Decimal:
    """把多买的份数按市价卖掉，返回收回的钱（扣手续费）。卖不掉的部分按 0 算。"""
    sold = proceeds = Decimal(0)
    for price, size in bids(book, leg.side):
        if sold == units:
            break
        take = min(size, units - sold)
        sold += take
        proceeds += take * (price - fee_per_share(price, leg.fee))
    return proceeds


def pair_sides(feasible: set[tuple[bool, bool]]) -> list[tuple[str, str]]:
    """两个盘口 A、B，给出哪些真假组合可能发生，返回各买 1 份能保底收回 1 的买法。

    例：A 成立则 B 必然成立，就是排除 (True, False)，结果是买 A 的 NO 和 B 的 YES。
    """
    result = []
    for side_a, side_b in product((YES, NO), repeat=2):
        worst = min(
            (a if side_a == YES else not a) + (b if side_b == YES else not b) for a, b in feasible
        )
        if worst >= 1:
            result.append((side_a, side_b))
    return result

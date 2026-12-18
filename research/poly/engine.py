"""在线找机会：订单簿一变就重算相关的组合，记下机会的开始、结束和模拟成交结果。

引擎自己不取时间、不碰网络和数据库：时间由调用方传入，结果交给 sink，所以能用假数据完整测试。
"""

from collections import defaultdict
from dataclasses import dataclass, replace
from datetime import datetime
from decimal import Decimal
from typing import Protocol

from . import arb
from .arb import NO, YES, Combo, Leg, Plan
from .book import Book

MIN_UNITS = Decimal(5)  # 平台的最小下单份数
MIN_PROFIT = Decimal("0.10")  # 美元。再小的不记，免得被零头刷屏
DELAY = 5.0  # 秒。从看到机会到我们的单子到达，按 5 秒算


class Sink(Protocol):
    def opened(self, ts: datetime, combo: Combo, plan: Plan, books: dict[str, Book]) -> int: ...
    def closed(self, opp_id: int, ts: datetime, reason: str, peak_profit: Decimal) -> None: ...
    def simulated(self, opp_id: int, ts: datetime, matched, profit, note: str) -> None: ...


@dataclass
class _Open:
    id: int
    peak: Decimal


def build_combos(rows: list[tuple]) -> list[Combo]:
    """rows：(事件, 代币, 费率, 是否可交易, 是否可能新增选项)，每行是事件里一个互斥选项。

    - no_all：每个选项都买对手代币。至多一个选项成立，所以 k 条腿保底收回 k − 1。任意子集都成立。
    - yes_all：每个选项都买本身。必有一个成立，保底收回 1。只在选项齐全、不会再新增时成立。
    """
    events: dict[str, list[tuple]] = defaultdict(list)
    for row in rows:
        events[row[0]].append(row)
    combos = []
    for event_id, members in events.items():
        usable = [
            (token, fee) for _, token, fee, tradable, _ in members if tradable and fee is not None
        ]
        if len(usable) < 2:
            continue
        no_legs = tuple(Leg(token, NO, fee) for token, fee in usable)
        combos.append(
            Combo(f"no:{event_id}", "no_all", event_id, no_legs, Decimal(len(no_legs) - 1))
        )
        complete = len(usable) == len(members) and not any(m[4] for m in members)
        if complete:
            yes_legs = tuple(Leg(token, YES, fee) for token, fee in usable)
            combos.append(Combo(f"yes:{event_id}", "yes_all", event_id, yes_legs, Decimal(1)))
    return combos


class Engine:
    def __init__(self, books: dict[str, Book], sink: Sink):
        self.books = books
        self.sink = sink
        self.combos: dict[str, Combo] = {}
        self._by_token: dict[str, list[str]] = {}
        self._dirty: set[str] = set()
        self._open: dict[str, _Open] = {}
        self._due: list[tuple[float, tuple]] = []

    def set_combos(self, combos: list[Combo]) -> None:
        self.combos = {c.key: c for c in combos}
        by_token: dict[str, list[str]] = defaultdict(list)
        for c in combos:
            for leg in c.legs:
                by_token[leg.token].append(c.key)
        self._by_token = dict(by_token)
        self._dirty = set(self.combos)

    def on_change(self, token: str, book: Book) -> None:
        """订单簿每次变化都会调到这里，所以只做标记，不在这里算。"""
        self._dirty.update(self._by_token.get(token, ()))

    def tick(self, now: float, ts: datetime) -> None:
        keys = self._dirty | set(self._open)  # 开着的每次都看：某条腿失去同步时没有变化通知
        self._dirty = set()
        for key in keys:
            self._evaluate(key, now, ts)
        due = [d for d in self._due if d[0] <= now]
        self._due = [d for d in self._due if d[0] > now]
        for _, (step, *args) in due:
            (self._fill if step == "fill" else self._unwind)(now, ts, *args)

    # ---- 内部 ----

    def _usable(self, combo: Combo) -> Combo | None:
        """所有腿的订单簿都同步了才算。no_all 去掉买不到的腿，保底相应减少。"""
        books = [self.books.get(leg.token) for leg in combo.legs]
        if any(b is None or not b.synced for b in books):
            return None
        if combo.kind != "no_all":
            return combo
        legs = tuple(leg for leg, b in zip(combo.legs, books, strict=True) if b.bids)
        return (
            replace(combo, legs=legs, payout=Decimal(len(legs) - 1))
            if len(legs) >= 2
            else replace(combo, legs=())
        )

    def _evaluate(self, key: str, now: float, ts: datetime) -> None:
        combo = self.combos.get(key)
        opened = self._open.get(key)
        usable = self._usable(combo) if combo else None
        if usable is None:
            if opened:
                self._close(key, ts, "removed" if combo is None else "desync")
            return
        plan = arb.make_plan(usable, self.books) if usable.legs else None
        good = plan is not None and plan.units >= MIN_UNITS and plan.profit >= MIN_PROFIT
        if good and not opened:
            opp_id = self.sink.opened(ts, usable, plan, self.books)
            self._open[key] = _Open(opp_id, plan.profit)
            self._due.append((now + DELAY, ("fill", opp_id, usable, plan)))
        elif good:
            opened.peak = max(opened.peak, plan.profit)
        elif opened:
            self._close(key, ts, "gone")

    def _close(self, key: str, ts: datetime, reason: str) -> None:
        opened = self._open.pop(key)
        self.sink.closed(opened.id, ts, reason, opened.peak)

    def _fill(self, now: float, ts: datetime, opp_id: int, combo: Combo, plan: Plan) -> None:
        """5 秒后按当初的份数和限价去买。各条腿买到的不一样多时，多出来的再过 5 秒卖掉。"""
        books = [self.books.get(leg.token) for leg in combo.legs]
        if any(b is None or not b.synced for b in books):
            self.sink.simulated(opp_id, ts, None, None, "desync")
            return
        fills = [
            arb.fill(leg, b, plan.units, limit)
            for leg, b, limit in zip(combo.legs, books, plan.limits, strict=True)
        ]
        matched = min(got for got, _ in fills)
        spent = sum(cost for _, cost in fills)
        excess = [got - matched for got, _ in fills]
        if any(excess):
            self._due.append((now + DELAY, ("unwind", opp_id, combo, matched, spent, excess)))
            return
        note = "missed" if matched == 0 else "full" if matched == plan.units else "partial"
        self.sink.simulated(opp_id, ts, matched, matched * combo.payout - spent, note)

    def _unwind(
        self, now: float, ts: datetime, opp_id: int, combo: Combo, matched, spent, excess
    ) -> None:
        proceeds = Decimal(0)
        for leg, extra in zip(combo.legs, excess, strict=True):
            book = self.books.get(leg.token)
            if extra and book is not None and book.synced:
                proceeds += arb.unwind(leg, book, extra)
        self.sink.simulated(
            opp_id, ts, matched, matched * combo.payout - spent + proceeds, "legged"
        )

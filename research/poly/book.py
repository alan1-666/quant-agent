"""在内存里重建一个代币的订单簿：快照打底，增量逐条应用，靠序号发现丢消息。"""

from decimal import Decimal

OK, IGNORED, GAP = "ok", "ignored", "gap"


class Book:
    __slots__ = ("bids", "asks", "seq", "epoch", "hash", "synced")

    def __init__(self) -> None:
        self.bids: dict[Decimal, Decimal] = {}
        self.asks: dict[Decimal, Decimal] = {}
        self.seq: int | None = None  # 快照不带序号，所以第一条增量之后才有
        self.epoch: str | None = None
        self.hash: str | None = None
        self.synced = False  # 收到快照之前、发现跳号之后，都不可用

    def reset(self, snapshot: dict) -> None:
        """用一份完整快照覆盖。"""
        self.bids = {Decimal(x["price"]): Decimal(x["size"]) for x in snapshot.get("bids") or []}
        self.asks = {Decimal(x["price"]): Decimal(x["size"]) for x in snapshot.get("asks") or []}
        self.seq = self.epoch = None
        self.hash = snapshot.get("hash")
        self.synced = True

    def apply(self, change: dict) -> str:
        """应用一条增量：把某个价位的挂单量改成新值，0 表示这个价位没了。

        返回 OK；IGNORED（还没快照，或是重复的旧消息）；GAP（序号跳了或换了批次，订单簿作废）。
        """
        if not self.synced:
            return IGNORED
        seq, epoch = change["seq"], change["epoch"]
        if self.seq is not None:
            if epoch != self.epoch or seq > self.seq + 1:
                self.synced = False
                return GAP
            if seq <= self.seq:
                return IGNORED
        side = self.bids if change["side"] == "BUY" else self.asks
        price, size = Decimal(change["price"]), Decimal(change["size"])
        if size == 0:
            side.pop(price, None)
        else:
            side[price] = size
        self.seq, self.epoch, self.hash = seq, epoch, change.get("hash")
        return OK

    def best_bids(self, n: int) -> list[tuple[Decimal, Decimal]]:
        return sorted(self.bids.items(), reverse=True)[:n]

    def best_asks(self, n: int) -> list[tuple[Decimal, Decimal]]:
        return sorted(self.asks.items())[:n]

    def same_levels(self, snapshot: dict) -> bool:
        """和一份完整快照逐档比较，对账用。"""
        other = Book()
        other.reset(snapshot)
        return self.bids == other.bids and self.asks == other.asks

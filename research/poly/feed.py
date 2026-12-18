"""订单簿推送：订阅、在内存里重建、断线重连、跳号重同步。

一条连接是一个 Shard，负责一部分代币。任何异常都让这条连接整体重来：
清空它的订单簿，重新连接，重新分批订阅。快照和增量走同一条流，
所以「收到快照之后的增量」天然接得上，不需要另外对齐。
"""

import asyncio
import json
import time
from collections import Counter
from collections.abc import Callable

import websockets

from .book import GAP, OK, Book

WS_URL = "wss://ws-subscriptions-clob.polymarket.com/ws/market"
SUBSCRIBE_BATCH = 200  # 实测：一批 200 个时每个代币都会推快照，一次订几千个则不推
SUBSCRIBE_INTERVAL = 1.0  # 秒。实测每 0.05 秒一批会被服务端断开
PING_INTERVAL = 10
SILENCE_LIMIT = 30  # 这么久没有任何消息就当连接已死
MAX_BACKOFF = 60


def now_text() -> str:
    return time.strftime("%H:%M:%S")


def describe(error: BaseException) -> str:
    """TaskGroup 把真正的错误包在 ExceptionGroup 里，取最里面那个。"""
    while isinstance(error, BaseExceptionGroup) and error.exceptions:
        error = error.exceptions[0]
    return f"{type(error).__name__}: {error}"[:200]


class Shard:
    def __init__(
        self, name: str, tokens: list[str], on_change: Callable[[str, Book], None] | None = None
    ):
        self.name = name
        self.tokens = list(tokens)
        self.books: dict[str, Book] = {t: Book() for t in tokens}
        self.stats: Counter = Counter()
        self.on_change = on_change
        self._resync: asyncio.Queue[str] = asyncio.Queue()
        self._last_message = time.monotonic()
        self.last_error = ""

    # ---- 纯逻辑：处理一条已解析的消息，不碰网络 ----

    def handle(self, message: dict) -> None:
        kind = message.get("event_type")
        if kind == "book":
            book = self.books.get(message["asset_id"])
            if book is not None:
                book.reset(message)
                self.stats["snapshots"] += 1
                if self.on_change:
                    self.on_change(message["asset_id"], book)
        elif kind == "price_change":
            for change in message["price_changes"]:
                token = change["asset_id"]
                book = self.books.get(token)
                if book is None:
                    continue  # 盘口的另一个代币也会一起推过来，我们没订它
                result = book.apply(change)
                if result == OK:
                    self.stats["changes"] += 1
                    if self.on_change:
                        self.on_change(token, book)
                elif result == GAP:
                    self.stats["gaps"] += 1
                    self._resync.put_nowait(token)

    def synced(self) -> list[str]:
        return [t for t, b in self.books.items() if b.synced]

    def add_tokens(self, tokens: list[str]) -> None:
        """运行中加新代币。它们没有快照，走重同步的路拿快照。"""
        for t in tokens:
            if t not in self.books:
                self.books[t] = Book()
                self.tokens.append(t)
                self._resync.put_nowait(t)

    # ---- 网络 ----

    async def run_forever(self) -> None:
        backoff = 1
        while True:
            started = time.monotonic()
            try:
                await self._session()
            except asyncio.CancelledError:
                raise
            except Exception as e:  # 断线、超时、协议错误：都重连
                self.stats["reconnects"] += 1
                self.last_error = (
                    f"{now_text()} 连了 {time.monotonic() - started:.0f} 秒后断开：{describe(e)}"
                )
            for book in self.books.values():
                book.synced = False
            backoff = 1 if time.monotonic() - started > 60 else min(backoff * 2, MAX_BACKOFF)
            await asyncio.sleep(backoff)

    async def _session(self) -> None:
        while not self._resync.empty():  # 整条连接都要重订，旧的重同步请求作废
            self._resync.get_nowait()
        self._last_message = time.monotonic()
        async with websockets.connect(WS_URL, max_size=None, ping_interval=None) as ws:
            async with asyncio.TaskGroup() as group:
                group.create_task(self._read(ws))
                group.create_task(self._subscribe_all(ws))
                group.create_task(self._keepalive(ws))
                group.create_task(self._resync_loop(ws))

    async def _read(self, ws) -> None:
        async for raw in ws:
            self._last_message = time.monotonic()
            if not raw or raw[0] not in "[{":
                continue  # PONG、NO NEW ASSETS 这类纯文本
            data = json.loads(raw)
            for message in data if isinstance(data, list) else [data]:
                self.handle(message)

    async def _subscribe_all(self, ws) -> None:
        for i in range(0, len(self.tokens), SUBSCRIBE_BATCH):
            batch = self.tokens[i : i + SUBSCRIBE_BATCH]
            head = {"type": "market"} if i == 0 else {"operation": "subscribe"}
            await ws.send(json.dumps({"assets_ids": batch, **head}))
            await asyncio.sleep(SUBSCRIBE_INTERVAL)

    async def _keepalive(self, ws) -> None:
        while True:
            await asyncio.sleep(PING_INTERVAL)
            if time.monotonic() - self._last_message > SILENCE_LIMIT:
                raise TimeoutError("推送静默超时")
            await ws.send("PING")

    async def _resync_loop(self, ws) -> None:
        """重复订阅不会重发快照，所以先退订再订阅。攒一小批一起做。"""
        while True:
            tokens = {await self._resync.get()}
            await asyncio.sleep(1)
            while not self._resync.empty() and len(tokens) < SUBSCRIBE_BATCH:
                tokens.add(self._resync.get_nowait())
            batch = sorted(tokens)
            await ws.send(json.dumps({"assets_ids": batch, "operation": "unsubscribe"}))
            await asyncio.sleep(0.5)
            await ws.send(json.dumps({"assets_ids": batch, "operation": "subscribe"}))
            self.stats["resyncs"] += len(batch)
            await asyncio.sleep(SUBSCRIBE_INTERVAL)


def make_shards(tokens: list[str], count: int, on_change=None) -> list[Shard]:
    return [Shard(f"s{i}", tokens[i::count], on_change) for i in range(count)]

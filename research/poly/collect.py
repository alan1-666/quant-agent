"""采集入口。

python -m research.poly.collect markets   拉一遍全部未关闭盘口（部署后每小时跑一次）
python -m research.poly.collect books     每 30 秒取一轮订单簿，一直跑
python -m research.poly.collect check     最近 24 小时有没有中断
"""

import asyncio
import os
import random
import sys
import time
from collections import Counter
from datetime import UTC, datetime

from . import clob, gamma, store
from .engine import Engine, build_combos
from .feed import Shard, make_shards
from .ladders import build_ladders
from .http import new_client

HEARTBEAT = 30  # 秒
RECON_INTERVAL = 60
RECON_SAMPLE = 400
TOKEN_REFRESH = 600
TICK = 0.25  # 秒。订单簿变化后最多这么久重算一次
SHARDS = int(os.environ.get("POLY_SHARDS", "4"))
MIN_EVENT_VOLUME = float(os.environ.get("POLY_MIN_EVENT_VOLUME", "1000"))  # 美元，架构文档 §15


def now() -> datetime:
    return datetime.now(UTC)


def collect_markets(conn, client) -> int:
    started = now()
    n = 0
    try:
        batch: list[dict] = []
        for market in gamma.iter_open_markets(client):
            batch.append(gamma.market_row(market))
            if len(batch) == 500:
                store.upsert_markets(conn, batch, started)
                n, batch = n + len(batch), []
        store.upsert_markets(conn, batch, started)
        n += len(batch)
    except Exception as e:
        store.record_round(conn, "markets", started, now(), n, n, repr(e))
        raise
    store.record_round(conn, "markets", started, now(), n, n)
    return n


async def heartbeat(conn, shards: list[Shard]) -> None:
    last = 0
    while True:
        started = now()
        await asyncio.sleep(HEARTBEAT)
        total = Counter()
        for s in shards:
            total.update(s.stats)
        synced = sum(len(s.synced()) for s in shards)
        store.record_round(conn, "feed", started, now(), synced, total["changes"] - last)
        print(
            f"{now():%H:%M:%S} 已同步 {synced}/{sum(len(s.tokens) for s in shards)}，"
            f"增量 {total['changes'] - last}，跳号 {total['gaps']}，重连 {total['reconnects']}",
            flush=True,
        )
        last = total["changes"]
        for s in shards:
            if s.last_error:
                print(f"  {s.name} {s.last_error}", flush=True)
                s.last_error = ""


def compare(shards: list[Shard], sample: list[str], rest: dict[str, dict]) -> tuple[int, int, int]:
    """返回 (比过的, 不一致的, 比过的里收到过增量的)。

    只在本地和 REST 的 hash 相同时才比：hash 不同说明这中间订单簿又变了，比了也没意义。
    不一致的代币送去重同步。
    """
    owner = {t: s for s in shards for t in s.books}
    compared = wrong = touched = 0
    for token in sample:
        book, snapshot = owner[token].books[token], rest.get(token)
        if snapshot is None or not book.synced or book.hash != snapshot.get("hash"):
            continue
        compared += 1
        touched += book.seq is not None
        if not book.same_levels(snapshot):
            wrong += 1
            book.synced = False
            owner[token]._resync.put_nowait(token)
    return compared, wrong, touched


async def reconcile(conn, client, shards: list[Shard]) -> None:
    while True:
        await asyncio.sleep(RECON_INTERVAL)
        started = now()
        synced = [t for s in shards for t in s.synced()]
        sample = random.sample(synced, min(RECON_SAMPLE, len(synced)))
        try:
            rest = await asyncio.to_thread(clob.fetch_books, client, sample)
        except Exception as e:
            store.record_round(conn, "recon", started, now(), 0, 0, repr(e))
            continue
        compared, wrong, touched = compare(shards, sample, rest)
        store.record_round(conn, "recon", started, now(), compared, wrong)
        print(
            f"{now():%H:%M:%S} 对账：抽 {len(sample)}，可比 {compared}（其中收到过增量的 {touched}），不一致 {wrong}",
            flush=True,
        )


async def refresh_tokens(conn, shards: list[Shard], books: dict, engine: Engine) -> None:
    """盘口列表每小时更新一次，新出现的代币加到最空的那条连接上，组合也跟着重建。"""
    while True:
        await asyncio.sleep(TOKEN_REFRESH)
        combos = load_combos(conn)
        for token in combo_tokens(combos):
            if token not in books:
                shard = min(shards, key=lambda s: len(s.tokens))
                shard.add_tokens([token])
                books[token] = shard.books[token]
        engine.set_combos(combos)


async def run_engine(engine: Engine) -> None:
    while True:
        await asyncio.sleep(TICK)
        engine.tick(time.monotonic(), now())


def load_combos(conn) -> list:
    """互斥选项的组合，加上同事件内的日期和价格梯子。"""
    return build_combos(store.combo_rows(conn, MIN_EVENT_VOLUME)) + build_ladders(
        store.ladder_rows(conn, MIN_EVENT_VOLUME)
    )


def combo_tokens(combos) -> list[str]:
    """只订组合用得到的代币。实测按事件成交额全订的话，八成的代币不在任何组合里，白占流量。"""
    return sorted({leg.token for combo in combos for leg in combo.legs})


async def run_feed(conn, client) -> None:
    combos = load_combos(conn)
    tokens = combo_tokens(combos)
    books: dict = {}
    engine = Engine(books, store.OppSink(conn))
    shards = make_shards(tokens, SHARDS, engine.on_change)
    for shard in shards:
        books.update(shard.books)
    engine.set_combos(combos)
    print(
        f"订阅 {len(tokens)} 个代币，分 {SHARDS} 条连接；组合 {len(engine.combos)} 个", flush=True
    )
    async with asyncio.TaskGroup() as group:
        for shard in shards:
            group.create_task(shard.run_forever())
        group.create_task(heartbeat(conn, shards))
        group.create_task(reconcile(conn, client, shards))
        group.create_task(refresh_tokens(conn, shards, books, engine))
        group.create_task(run_engine(engine))


def main(argv: list[str]) -> int:
    command = argv[1] if len(argv) > 1 else ""
    conn = store.connect()
    store.init_schema(conn)
    if command == "check":
        failed = False
        for kind, limit in (("feed", HEARTBEAT * 4), ("markets", 2 * 3600)):
            n, gap = store.max_gap_seconds(conn, kind, 24)
            ok = gap is not None and n > 0 and gap <= limit
            state = "正常" if ok else "有中断"
            print(f"{kind}: 成功 {n} 轮，最大间隔 {gap} 秒，上限 {limit} 秒，{state}")
            failed = failed or not ok
        return 1 if failed else 0  # 有中断时退出码非 0，方便接告警
    client = new_client()
    if command == "markets":
        print(f"盘口 {collect_markets(conn, client)} 个")
        return 0
    if command == "feed":
        asyncio.run(run_feed(conn, client))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

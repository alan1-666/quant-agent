"""采集入口。

python -m research.poly.collect markets   拉一遍全部未关闭盘口（部署后每小时跑一次）
python -m research.poly.collect books     每 30 秒取一轮订单簿，一直跑
python -m research.poly.collect check     最近 24 小时有没有中断
"""

import os
import sys
import time
from datetime import UTC, datetime

from . import clob, gamma, store
from .http import new_client

BOOK_INTERVAL = 30  # 秒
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


def changed_books(books: dict, last: dict) -> dict:
    """只留和上一轮不同的，并更新 last。"""
    changed = {t: b for t, b in books.items() if last.get(t) != b}
    last.update(changed)
    return changed


def collect_books_once(conn, client, last: dict) -> tuple[int, int]:
    started = now()
    try:
        tokens = store.tokens_to_poll(conn, MIN_EVENT_VOLUME)
        books = clob.fetch_books(client, tokens)
        changed = changed_books(books, last)
        store.insert_books(conn, started, changed)
    except Exception as e:
        store.record_round(conn, "books", started, now(), 0, 0, repr(e))
        raise
    store.record_round(conn, "books", started, now(), len(books), len(changed))
    return len(books), len(changed)


def main(argv: list[str]) -> int:
    command = argv[1] if len(argv) > 1 else ""
    conn = store.connect()
    store.init_schema(conn)
    if command == "check":
        for kind, limit in (("books", BOOK_INTERVAL * 4), ("markets", 2 * 3600)):
            n, gap = store.max_gap_seconds(conn, kind, 24)
            ok = gap is not None and n > 0 and gap <= limit
            print(
                f"{kind}: 成功 {n} 轮，最大间隔 {gap} 秒，上限 {limit} 秒，{'正常' if ok else '有中断'}"
            )
        return 0
    client = new_client()
    if command == "markets":
        print(f"盘口 {collect_markets(conn, client)} 个")
        return 0
    if command == "books":
        last: dict = {}
        while True:
            t0 = time.monotonic()
            try:
                n, changed = collect_books_once(conn, client, last)
                print(f"{now():%H:%M:%S} 代币 {n}，有变化 {changed}", flush=True)
            except Exception as e:  # 单轮失败已记进 poly_round，下一轮接着来
                print(f"{now():%H:%M:%S} 本轮失败：{e!r}", flush=True)
            time.sleep(max(0.0, BOOK_INTERVAL - (time.monotonic() - t0)))
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

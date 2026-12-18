import os
import uuid
from datetime import UTC, datetime, timedelta

import pytest

from research.poly import gamma, store

pytestmark = pytest.mark.skipif(
    "QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres：设置 QUANT_DATABASE_URL"
)


@pytest.fixture
def conn():
    c = store.connect()
    schema = f"test_{uuid.uuid4().hex[:12]}"
    c.execute(f"create schema {schema}")
    c.execute(f"set search_path to {schema}")
    store.init_schema(c)
    yield c
    c.execute(f"drop schema {schema} cascade")
    c.close()


def market(id, event, volume, *, accepting=True, tokens=True):
    return gamma.market_row(
        {
            "id": id,
            "events": [{"id": event}] if event else [],
            "volume24hr": volume,
            "acceptingOrders": accepting,
            "clobTokenIds": f'["{id}a", "{id}b"]' if tokens else "",
        }
    )


def test_upsert_is_idempotent_and_keeps_first_seen(conn):
    t1 = datetime(2026, 12, 18, 1, tzinfo=UTC)
    store.upsert_markets(conn, [market(1, "e", 5)], t1)
    store.upsert_markets(conn, [market(1, "e", 9)], t1 + timedelta(hours=1))
    rows = conn.execute(
        "select volume_24h, last_seen, first_seen, tokens from poly_market"
    ).fetchall()
    assert len(rows) == 1
    volume, last_seen, first_seen, tokens = rows[0]
    assert volume == 9 and last_seen == t1 + timedelta(hours=1) and first_seen < datetime.now(UTC)
    assert tokens == ["1a", "1b"]
    store.upsert_markets(conn, [], t1)


def test_tokens_to_poll_needs_two_live_markets_and_enough_volume(conn):
    seen = datetime.now(UTC)
    store.upsert_markets(
        conn,
        [
            market(1, "busy", 600),
            market(2, "busy", 500),
            market(3, "quiet", 10),
            market(4, "quiet", 10),
            market(5, "single", 9999),
            market(6, None, 9999),
            market(7, "busy", 0, accepting=False),
            market(8, "busy", 0, tokens=False),
        ],
        seen,
    )
    # 很久没再出现在未关闭列表里的盘口，视为已关闭
    store.upsert_markets(conn, [market(9, "busy", 5000)], seen - timedelta(hours=5))
    assert store.tokens_to_poll(conn, 1000) == ["1a", "2a"]
    assert store.tokens_to_poll(conn, 10) == ["1a", "2a", "3a", "4a"]


def test_books_and_gap_check(conn):
    now = datetime.now(UTC)
    store.insert_books(conn, now, {"t": ([["0.3", "1"]], [["0.4", "2"]])})
    assert conn.execute("select bids, asks from poly_book").fetchone() == (
        [["0.3", "1"]],
        [["0.4", "2"]],
    )
    assert store.max_gap_seconds(conn, "books", 24) == (0, None)
    for minutes_ago, error in ((30, None), (20, "boom"), (10, None)):
        t = now - timedelta(minutes=minutes_ago)
        store.record_round(conn, "books", t, t, 1, 1, error)
    n, gap = store.max_gap_seconds(conn, "books", 24)
    assert n == 2 and 1190 <= gap <= 1210  # 失败的那轮不算，所以最大间隔是 20 分钟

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


def test_gap_check(conn):
    now = datetime.now(UTC)
    assert store.max_gap_seconds(conn, "feed", 24) == (0, None)
    for minutes_ago, error in ((30, None), (20, "boom"), (10, None)):
        t = now - timedelta(minutes=minutes_ago)
        store.record_round(conn, "feed", t, t, 1, 1, error)
    n, gap = store.max_gap_seconds(conn, "feed", 24)
    assert n == 2 and 1190 <= gap <= 1210  # 失败的那轮不算，所以最大间隔是 20 分钟


def test_combo_rows_and_opportunity_lifecycle(conn):
    from decimal import Decimal as D

    from research.poly.book import Book
    from research.poly.engine import Engine, build_combos

    seen = datetime.now(UTC)

    def neg(id, event, volume, **kw):
        row = market(id, event, volume, **kw)
        row["neg_risk"] = True
        return row

    store.upsert_markets(
        conn, [neg(1, "e", 900), neg(2, "e", 900), neg(3, "quiet", 1), neg(4, "quiet", 1)], seen
    )
    store.upsert_markets(conn, [market(5, "e", 0)], seen)  # 同事件里不是互斥选项的盘口不算
    # 很久没再出现在未关闭列表里的盘口视为已关闭；暂时不能交易的仍算事件的一个选项
    store.upsert_markets(conn, [neg(6, "e", 5000)], seen - timedelta(hours=5))
    store.upsert_markets(conn, [neg(7, "e", 0, accepting=False)], seen)
    rows = store.combo_rows(conn, 1000)
    assert sorted(rows) == [
        ("e", "1a", D(0), True, False),
        ("e", "2a", D(0), True, False),
        ("e", "7a", D(0), False, False),
    ]
    rows = [r for r in rows if r[3]]

    books = {"1a": Book(), "2a": Book()}
    engine = Engine(books, store.OppSink(conn))
    engine.set_combos([c for c in build_combos(rows) if c.kind == "yes_all"])
    for token, price in (("1a", "0.40"), ("2a", "0.50")):
        books[token].reset({"bids": [], "asks": [{"price": price, "size": "100"}]})
    engine.tick(0.0, seen)
    engine.tick(5.0, seen + timedelta(seconds=5))
    books["2a"].reset({"bids": [], "asks": [{"price": "0.70", "size": "100"}]})
    engine.on_change("2a", books["2a"])
    engine.tick(6.0, seen + timedelta(seconds=6))
    row = conn.execute(
        "select key, kind, n_legs, units, cost, profit, legs->0->>'limit', close_reason, peak_profit, "
        "sim_matched, sim_profit, sim_note, closed - opened from poly_opp"
    ).fetchone()
    assert row == ("yes:e", "yes_all", 2, 100, D("90.00"), D("10.00"), "0.40", "gone", D("10.00"),
                   100, D("10.00"), "full", timedelta(seconds=6))  # fmt: skip


def test_ladder_rows_only_tradable_non_exclusive_markets_in_busy_events(conn):
    from research.poly.ladders import build_ladders

    seen = datetime.now(UTC)
    rows = []
    for id, item, end in (
        (1, "December 31, 2026", "2027-01-01T04:59:00Z"),
        (2, "June 30, 2027", "2027-07-01T03:59:00Z"),
    ):
        r = market(id, "e", 800)
        r.update(event_title="X by...?", group_item_title=item, end_date=end)
        rows.append(r)
    exclusive = market(3, "e", 800)
    exclusive["neg_risk"] = True
    store.upsert_markets(
        conn,
        rows
        + [
            exclusive,
            market(4, "e", 0, accepting=False),
            market(5, "quiet", 1),
            market(6, "quiet", 1),
        ],
        seen,
    )
    got = store.ladder_rows(conn, 1000)
    assert sorted(r[2] for r in got) == ["1", "2"]
    assert [c.key for c in build_ladders(got)] == ["date_ladder:e:1>2"]

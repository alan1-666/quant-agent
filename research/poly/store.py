"""Postgres 读写。连接串来自环境变量 QUANT_DATABASE_URL。"""

import os
from datetime import datetime
from pathlib import Path

import psycopg
from psycopg.types.json import Jsonb

JSON_COLUMNS = ("outcomes", "tokens", "raw")


def connect() -> psycopg.Connection:
    return psycopg.connect(os.environ["QUANT_DATABASE_URL"], autocommit=True)


def init_schema(conn: psycopg.Connection) -> None:
    conn.execute(Path(__file__).with_name("schema.sql").read_text())


def upsert_markets(conn: psycopg.Connection, rows: list[dict], seen: datetime) -> None:
    if not rows:
        return
    cols = list(rows[0])
    updates = ", ".join(f"{c} = excluded.{c}" for c in cols if c != "id")
    sql = (
        f"insert into poly_market ({', '.join(cols)}, last_seen) "
        f"values ({', '.join(['%s'] * len(cols))}, %s) "
        f"on conflict (id) do update set {updates}, last_seen = excluded.last_seen"
    )
    values = [
        [Jsonb(r[c]) if c in JSON_COLUMNS and r[c] is not None else r[c] for c in cols] + [seen]
        for r in rows
    ]
    with conn.cursor() as cur:
        cur.executemany(sql, values)


def insert_books(conn: psycopg.Connection, ts: datetime, books: dict) -> None:
    with conn.cursor() as cur:
        cur.executemany(
            "insert into poly_book (token_id, ts, bids, asks) values (%s, %s, %s, %s)",
            [(t, ts, Jsonb(bids), Jsonb(asks)) for t, (bids, asks) in books.items()],
        )


def record_round(conn, kind: str, started: datetime, finished: datetime, n: int, n_changed: int,
                 error: str | None = None) -> None:  # fmt: skip
    conn.execute(
        "insert into poly_round (kind, started, finished, n, n_changed, error) "
        "values (%s, %s, %s, %s, %s, %s)",
        (kind, started, finished, n, n_changed, error),
    )


def tokens_to_poll(conn: psycopg.Connection, min_event_volume: float) -> list[str]:
    """同一事件里有两个以上盘口、事件 24 小时成交额达到门槛的，轮询每个盘口的第一个代币。

    另一个代币的订单簿是它的镜像（卖价 = 1 − 买价，数量相同），不用再取。
    """
    rows = conn.execute(
        """
        with live as (
            select * from poly_market
            where accepting_orders and tokens is not null
              and last_seen >= (select max(last_seen) from poly_market) - interval '3 hours'
        ), busy as (
            select event_id from live where event_id is not null
            group by event_id having count(*) >= 2 and sum(volume_24h) >= %s
        )
        select tokens->>0 from live where event_id in (select * from busy)
        """,
        (min_event_volume,),
    ).fetchall()
    return sorted({r[0] for r in rows})


def max_gap_seconds(conn: psycopg.Connection, kind: str, hours: int) -> tuple[int, float | None]:
    """最近若干小时里成功的轮数，以及相邻两轮开始时间的最大间隔（含最后一轮到现在）。"""
    row = conn.execute(
        """
        with ok as (
            select started from poly_round
            where kind = %s and error is null and started >= now() - make_interval(hours => %s)
            union all select now()
        ), gaps as (
            select started - lag(started) over (order by started) as gap from ok
        )
        select (select count(*) - 1 from ok), extract(epoch from max(gap)) from gaps
        """,
        (kind, hours),
    ).fetchone()
    return row[0], float(row[1]) if row[1] is not None else None

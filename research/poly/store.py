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


def record_round(conn, kind: str, started: datetime, finished: datetime, n: int, n_changed: int,
                 error: str | None = None) -> None:  # fmt: skip
    conn.execute(
        "insert into poly_round (kind, started, finished, n, n_changed, error) "
        "values (%s, %s, %s, %s, %s, %s)",
        (kind, started, finished, n, n_changed, error),
    )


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


def combo_rows(conn: psycopg.Connection, min_event_volume: float) -> list[tuple]:
    """engine.build_combos 的输入：成交额达标的事件里，每个互斥选项一行。"""
    return conn.execute(
        """
        with open_m as (
            select * from poly_market
            where last_seen >= (select max(last_seen) from poly_market) - interval '3 hours'
        ), busy as (
            select event_id from open_m
            where event_id is not null and accepting_orders and tokens is not null
            group by event_id having count(*) >= 2 and sum(volume_24h) >= %s
        )
        select event_id, tokens->>0, fee_rate, accepting_orders and tokens is not null, neg_risk_augmented
        from open_m where neg_risk and event_id in (select * from busy)
        """,
        (min_event_volume,),
    ).fetchall()


def ladder_rows(conn: psycopg.Connection, min_event_volume: float) -> list[tuple]:
    """ladders.build_ladders 的输入：成交额达标的事件里，能交易的普通（非互斥）盘口。"""
    return conn.execute(
        """
        with live as (
            select * from poly_market
            where last_seen >= (select max(last_seen) from poly_market) - interval '3 hours'
              and accepting_orders and tokens is not null and event_id is not null
        ), busy as (
            select event_id from live group by event_id
            having count(*) >= 2 and sum(volume_24h) >= %s
        )
        select event_id, event_title, id, group_item_title, tokens->>0, fee_rate, end_date
        from live where not neg_risk and event_id in (select * from busy)
        """,
        (min_event_volume,),
    ).fetchall()


class OppSink:
    """把引擎的结果写进 poly_opp。"""

    def __init__(self, conn: psycopg.Connection):
        self.conn = conn

    def opened(self, ts, combo, plan, books) -> int:
        from . import arb  # 避免循环导入

        legs = [
            {
                "token": leg.token,
                "side": leg.side,
                "limit": str(limit),
                "asks": [[str(p), str(s)] for p, s in arb.asks(books[leg.token], leg.side)[:5]],
            }
            for leg, limit in zip(combo.legs, plan.limits, strict=True)
        ]
        return self.conn.execute(
            "insert into poly_opp (key, kind, event_id, n_legs, payout, opened, units, cost, profit, legs) "
            "values (%s, %s, %s, %s, %s, %s, %s, %s, %s, %s) returning id",
            (combo.key, combo.kind, combo.event_id, len(combo.legs), combo.payout, ts,
             plan.units, plan.cost, plan.profit, Jsonb(legs)),
        ).fetchone()[0]  # fmt: skip

    def closed(self, opp_id, ts, reason, peak_profit) -> None:
        self.conn.execute(
            "update poly_opp set closed = %s, close_reason = %s, peak_profit = %s where id = %s",
            (ts, reason, peak_profit, opp_id),
        )

    def simulated(self, opp_id, ts, matched, profit, note) -> None:
        self.conn.execute(
            "update poly_opp set sim_at = %s, sim_matched = %s, sim_profit = %s, sim_note = %s where id = %s",
            (ts, matched, profit, note, opp_id),
        )

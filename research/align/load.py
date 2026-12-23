"""把三项比对要的东西读进来：记录文件、数据湖、重放结果、回测结果、模拟盘的库。"""

import json
from datetime import UTC, date, datetime
from decimal import Decimal
from pathlib import Path

import numpy as np
import polars as pl

from research.align.compare import DAY_NS, AlignError, Book
from research.data.binance import to_fixed
from research.data.colfile import read_dataset

# 和 msg.hpp 的 TargetWeight 同名同类型。策略一整天都没输出时，拿它造一张空表
TARGET_WEIGHT = np.dtype(
    [("bar_close_ns", "<i8"), ("strategy_id", "<u4"), ("instrument_id", "<u4"), ("index", "<u4"), ("n", "<u4"), ("weight", "<f8")]
)  # fmt: skip


def day_range(day: date) -> tuple[int, int]:
    start = int(datetime(day.year, day.month, day.day, tzinfo=UTC).timestamp()) * 1_000_000_000
    return start, start + DAY_NS


def messages(paths: list[Path], kind: str) -> np.ndarray | None:
    """几个记录文件里同一种消息，按给的顺序接起来，所以文件要按时间先后给。一条都没有返回 None。"""
    from research.data import recfile

    parts = [found[kind] for p in paths if kind in (found := recfile.read(p))]
    return np.concatenate(parts) if parts else None


def instruments(refdata: Path) -> dict[int, dict]:
    return {i["id"]: i for i in json.loads(refdata.read_text())["instruments"]}


def rest_path(root: Path, symbol: str, day: date) -> Path:
    return root / "lake/binance_um/klines_1m_rest" / symbol / f"{day:%Y-%m-%d}.parquet"


def lake_bars(root: Path, info: dict, day: date) -> dict[str, np.ndarray]:
    """数据湖里一个品种一天的 1 分钟线，转成和 Kline 消息一样的整数。

    币安官方按月打包，月底之后才有；当月的用 fetch.py 按天取的那份。其余场所本来就按天分文件。
    """
    folder = root / "lake" / info["venue"] / "klines_1m" / info["symbol"]
    if info["venue"] == "binance_um":
        paths = [folder / f"{day:%Y-%m}.parquet", rest_path(root, info["symbol"], day)]
        hint = "，当月的先用 research.align.fetch 取"
    else:
        paths, hint = [folder / f"{day:%Y-%m-%d}.parquet"], ""
    path = next((p for p in paths if p.exists()), None)
    if path is None:
        missing = "，也没有 ".join(str(p.relative_to(root)) for p in paths)
        raise AlignError(f"数据湖里还没有 {missing}{hint}")
    start, end = day_range(day)
    df = pl.read_parquet(path).filter(
        pl.col("open_time_ms").is_between(start // 1_000_000, end // 1_000_000, closed="left")
    )
    out = {"open_time_ns": df["open_time_ms"].to_numpy() * 1_000_000}
    for f in ("open", "high", "low", "close"):
        out[f] = to_fixed(df[f], info["price_exp"])
    return out | {"volume": to_fixed(df["volume"], info["qty_exp"])}


def replayed(out: Path) -> tuple[dict, dict, int]:
    """`backtest --replay --out` 的目录 → calls、targets、策略编号。"""
    doc = json.loads((out / "replay.json").read_text())
    return read_dataset(out / "calls"), read_dataset(out / "targets"), doc["strategy_id"]


def backtest_book(out: Path) -> tuple[Book, int]:
    """回测输出目录 → 成交和权益、初始资金（10^-8）。

    回测的主动成交记在 K 线开盘的那一刻，也就是上一根收盘、记权益的那一刻，但那条权益里还没有它。
    往后挪 1 纳秒，它才和它的手续费、和模拟盘晚几百毫秒的同一笔落在同一天。挂单成交记在收盘时刻，不用动。
    """
    initial = Decimal(json.loads((out / "result.json").read_text())["equity"]["initial"])
    equity, fills = read_dataset(out / "equity"), dict(read_dataset(out / "fills"))
    fills["ts_ns"] = fills["ts_ns"] + (fills["is_maker"] == 0)
    book = Book(fills, {"ts_ns": equity["time_ns"], "equity": equity["equity"]})  # fmt: skip
    return book, int(initial.scaleb(8))


def live_book(conn, account_id: int, strategy_id: int, mode: str = "paper") -> Book:
    """库里一个账户跑一个策略以来的全部成交和权益（research/live/schema.sql）。"""

    def table(columns: tuple[str, ...], name: str, order: str) -> dict[str, np.ndarray]:
        rows = conn.execute(
            f"select {', '.join(columns)} from {name} "
            f"where account_id = %s and strategy_id = %s and mode = %s order by {order}",
            (account_id, strategy_id, mode),
        ).fetchall()
        return {c: np.array([r[c] for r in rows], dtype="<i8") for c in columns}

    fills = ("ts_ns", "instrument_id", "side", "price", "qty", "fee")
    return Book(
        table(fills, "live_fill", "ts_ns, boot, seq"),
        table(("ts_ns", "equity"), "live_equity", "ts_ns"),
    )

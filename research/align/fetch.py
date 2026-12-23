"""对齐测试要的当月行情。币安官方按月打包，月底之后才有；这里用 REST 按天取，跑完一天就能比。

    python -m research.align.fetch --instrument 1 --from 2026-12-01 --to 2026-12-20 [--root data]

写两份，都和官方月度数据分开放，不动回测和研究用的那份：
    <root>/lake/binance_um/klines_1m_rest/<SYMBOL>/<UTC 日期>.parquet   第一项的标准
    <root>/align/col/binance_um/<SYMBOL>/<bars|funding>/                第三项的回测用，--data 指到 <root>/align/col

第三项的回测要预热，所以 --from 要给到模拟盘开始之前够预热的那天。取过的日子不会再取。
"""

import argparse
from datetime import UTC, date, datetime, timedelta
from pathlib import Path

import httpx
import polars as pl

from research.align.compare import AlignError
from research.align.load import day_range, instruments, rest_path
from research.data.binance import REST, _pages, build_bars, build_funding
from research.data.colfile import write_dataset

COLUMNS = ("open", "high", "low", "close", "volume")


def fetch_day(client: httpx.Client, root: Path, symbol: str, day: date) -> pl.DataFrame:
    """一天的 1 分钟线，价格和数量保留成十进制字符串。必须是完整的 1440 根才落盘。"""
    path = rest_path(root, symbol, day)
    if path.exists():
        return pl.read_parquet(path)
    start, end = (ns // 1_000_000 for ns in day_range(day))
    rows = _pages(client, f"{REST}/klines", {"symbol": symbol, "interval": "1m"}, lambda r: r[0], start, end - 1)  # fmt: skip
    if [r[0] for r in rows] != list(range(start, end, 60_000)):
        raise AlignError(f"{symbol} {day}：接口给了 {len(rows)} 根，不是从零点起连续的 1440 根")
    df = pl.DataFrame({"open_time_ms": [r[0] for r in rows]} | {c: [r[k] for r in rows] for k, c in enumerate(COLUMNS, 1)})  # fmt: skip
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    df.write_parquet(tmp)
    tmp.rename(path)  # 写完再改名：中途断掉不会留下半个文件
    return df


def fetch(client: httpx.Client, root: Path, info: dict, first: date, last: date) -> dict[str, int]:
    """first 到 last（含）的行情，一天一份进数据湖，再合成一份回测用的列文件。返回各数据集的行数。"""
    if info["venue"] != "binance_um":
        raise AlignError(f"{info['symbol']} 不是币安永续，它的数据湖本来就按天分文件")
    if not first <= last < datetime.now(UTC).date():
        raise AlignError("日期范围不对：结束那天要已经过完（UTC）")
    symbol = info["symbol"]
    days = [first + timedelta(i) for i in range((last - first).days + 1)]
    bars = build_bars([fetch_day(client, root, symbol, d) for d in days], info["price_exp"], f"{symbol} K 线")  # fmt: skip

    # 结束那一刻的结算也要；结算时间有几毫秒的抖动，多给 1 秒
    start, end = day_range(first)[0] // 1_000_000, day_range(last)[1] // 1_000_000 + 1000
    rows = _pages(client, f"{REST}/fundingRate", {"symbol": symbol}, lambda r: r["fundingTime"], start, end)  # fmt: skip
    if not rows or not all(float(r["markPrice"] or 0) > 0 for r in rows):
        raise AlignError(f"{symbol}：这几天没有资金费记录，或者有的没给标记价格")
    marks = pl.DataFrame({"calc_time_ms": [r["fundingTime"] for r in rows], "rate": [r["fundingRate"] for r in rows], "mark": [r["markPrice"] for r in rows]})  # fmt: skip
    funding = build_funding([marks], marks, info["price_exp"], f"{symbol} 资金费")

    out = root / "align/col/binance_um" / symbol
    write_dataset(out / "bars", bars)
    write_dataset(out / "funding", funding)
    return {"bars": len(bars["open_time_ns"]), "funding": len(funding["rate"])}


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--root", type=Path, default=Path("data"))
    p.add_argument("--instrument", type=int, required=True)
    p.add_argument("--from", dest="first", type=date.fromisoformat, required=True, help="UTC 日期")
    p.add_argument("--to", dest="last", type=date.fromisoformat, required=True, help="含这一天")
    a = p.parse_args(argv)
    known = instruments(a.root / "refdata.json")
    if a.instrument not in known:
        raise AlignError(f"refdata 里没有品种 {a.instrument}")
    with httpx.Client(timeout=60) as client:
        print(fetch(client, a.root, known[a.instrument], a.first, a.last))


if __name__ == "__main__":
    main()

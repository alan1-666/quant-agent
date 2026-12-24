"""对齐测试要的最近行情，按天取，跑完一天就能比。

    python -m research.align.fetch --instrument 1 --from 2026-12-01 --to 2026-12-20 [--root data]

写到 <root>/align/col/<场所>/<品种>/<bars|funding>/，给第三项的回测用，--data 指到 <root>/align/col。
和回测、研究用的那份分开放。回测要预热，所以 --from 要给到模拟盘开始之前够预热的那天。

币安：官方按月打包，月底之后才有，这里用 REST 取。每天另存一份，给第一项当标准，取过的不再取：
    <root>/lake/binance_um/klines_1m_rest/<SYMBOL>/<UTC 日期>.parquet
    成员会进出的币（refdata 里有 members）只取在名单里的那几段。一天都不在的不取，旧的列文件删掉。
Hyperliquid：用自己录的分钟线和资金费，所以要在录制的那台机器上跑。录制开始之前的日子借币安的，见 _hyperliquid()。
"""

import argparse
import shutil
from datetime import UTC, date, datetime, timedelta
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.align.compare import AlignError
from research.align.load import day_range, instruments, recorded_from_path, rest_path
from research.data import hyperliquid
from research.data.binance import HOUR_MS, REST, DataError, _pages, build_bars, build_funding
from research.data.colfile import write_dataset

COLUMNS = ("open", "high", "low", "close", "volume")


def fetch_day(client: httpx.Client, root: Path, symbol: str, day: date, until_ns: int | None = None) -> pl.DataFrame:  # fmt: skip
    """一天的 1 分钟线，价格和数量保留成十进制字符串。必须是完整的 1440 根才落盘。
    until_ns：当天就下架的，只要到那一刻为止，不落盘。"""
    start, midnight = (ns // 1_000_000 for ns in day_range(day))
    end = min(midnight, until_ns // 1_000_000) if until_ns else midnight
    path = rest_path(root, symbol, day)
    if path.exists():
        return pl.read_parquet(path).filter(pl.col("open_time_ms") < end)
    rows = _pages(client, f"{REST}/klines", {"symbol": symbol, "interval": "1m"}, lambda r: r[0], start, end - 1)  # fmt: skip
    if [r[0] for r in rows] != list(range(start, end, 60_000)):
        raise AlignError(
            f"{symbol} {day}：接口给了 {len(rows)} 根，不是从零点起连续的 {(end - start) // 60_000} 根"
        )
    df = pl.DataFrame({"open_time_ms": [r[0] for r in rows]} | {c: [r[k] for r in rows] for k, c in enumerate(COLUMNS, 1)})  # fmt: skip
    if end < midnight:
        return df
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    df.write_parquet(tmp)
    tmp.rename(path)  # 写完再改名：中途断掉不会留下半个文件
    return df


def _days(start_ns: int, end_ns: int) -> list[date]:
    first, last = (datetime.fromtimestamp(ns // 10**9, UTC).date() for ns in (start_ns, end_ns - 1))
    return [first + timedelta(i) for i in range((last - first).days + 1)]


def _binance(client: httpx.Client, root: Path, info: dict, start_ns: int, end_ns: int) -> tuple[dict, dict, dict]:  # fmt: skip
    symbol = info["symbol"]
    bars = build_bars([fetch_day(client, root, symbol, d, end_ns) for d in _days(start_ns, end_ns)], info["price_exp"], f"{symbol} K 线")  # fmt: skip

    # 结束那一刻的结算也要；结算时间有几毫秒的抖动，多给 1 秒
    start, end = start_ns // 1_000_000, end_ns // 1_000_000 + 1000
    rows = _pages(client, f"{REST}/fundingRate", {"symbol": symbol}, lambda r: r["fundingTime"], start, end)  # fmt: skip
    if not rows or not all(float(r["markPrice"] or 0) > 0 for r in rows):
        raise AlignError(f"{symbol}：这几天没有资金费记录，或者有的没给标记价格")
    marks = pl.DataFrame({"calc_time_ms": [r["fundingTime"] for r in rows], "rate": [r["fundingRate"] for r in rows], "mark": [r["markPrice"] for r in rows]})  # fmt: skip
    return bars, build_funding([marks], marks, info["price_exp"], f"{symbol} 资金费"), {}


def _missing(day: date, bars: pl.DataFrame | None) -> str:
    """这一天缺了哪些分钟，写成一句话；一根不缺是空的。"""
    if bars is None:
        return f"{day} 整天没有"
    want = range(day_range(day)[0] // 1_000_000, day_range(day)[1] // 1_000_000, 60_000)
    lost = sorted(set(want) - set(bars["open_time_ms"]))
    if not lost:
        return ""
    return f"{day} 从 {datetime.fromtimestamp(lost[0] / 1000, UTC):%H:%M} 起缺 {len(lost)} 分钟"


def _hyperliquid(client: httpx.Client, root: Path, info: dict, start: int, end: int) -> tuple[dict, dict, dict]:  # fmt: skip
    """用录制的行情。录满第一天以后，一分钟都不能少，缺的全部列出来，不拿别家的去填。

    录满第一天之前的，价格和成交量借币安的，只够给看价格的指标预热：成交量比自己的大好几倍，看成交量的策略不能拿它预热。
    借了多少根写在返回值里；从哪天起全是自己录的，fetch() 还会写在列文件旁边，比对的日子落在它之前就不给比。
    官方按预言机价格结算资金费，没有录过，用那个整点的开盘价代替；结尾那个零点还没有下一根线，用最后一根的收盘价。
    """
    coin, lake, days = info["symbol"], root / "lake/hyperliquid", _days(start, end)
    have = {date.fromisoformat(f.stem): pl.read_parquet(f) for f in (lake / "klines_1m" / coin).glob("*.parquet")}  # fmt: skip
    if not have:
        raise DataError(f"{coin}：{lake} 里没有录制的分钟线。录制在研究机上，要在那边跑")
    full = min(have)
    if _missing(full, have[full]):  # 开始录的那天多半只有半天，整天当作没录
        full += timedelta(1)
    if days[-1] < full:
        raise DataError(f"{coin}：{full} 才录满第一天，要的这几天全在它之前")
    if lost := [m for d in days if d >= full and (m := _missing(d, have.get(d)))]:
        raise DataError(f"{coin} 的录制不全：{'；'.join(lost)}")

    borrowed = [fetch_day(client, root, f"{coin}USDT", d) for d in days if d < full]
    recorded = [have[d] for d in days if d >= full]
    bars = build_bars(recorded, info["price_exp"], f"{coin} 录制的 K 线")
    if borrowed:
        proxy, _ = hyperliquid.proxy_bars(borrowed, info["qty_exp"], f"{coin}（币安 {coin}USDT）")
        bars = {k: np.concatenate([proxy[k], v]) for k, v in bars.items()}

    prices = pl.concat([f.select("open_time_ms", "open") for f in borrowed + recorded])
    last = pl.DataFrame({"open_time_ms": [end // 1_000_000], "open": [recorded[-1]["close"][-1]]})
    funding = hyperliquid.funding_columns(
        pl.read_parquet(lake / "funding" / f"{coin}.parquet"),
        pl.concat([prices.filter(pl.col("open_time_ms") % HOUR_MS == 0), last]),
        info["price_exp"], start, end, f"{coin} 资金费",
    )  # fmt: skip
    return bars, funding, {"borrowed_bars": 1440 * len(borrowed), "recorded_from": f"{full}"}


def fetch(client: httpx.Client, root: Path, info: dict, first: date, last: date) -> dict:
    """first 到 last（含）的行情，合成一份回测用的列文件。返回各数据集的行数，Hyperliquid 还有借了多少根。

    有成员段的只取段内的，和研究用的那份同一个切法：段和段之间断开，回测当它下线。
    """
    convert = {"binance_um": _binance, "hyperliquid": _hyperliquid}.get(info["venue"])
    if convert is None:
        raise AlignError(f"{info['symbol']} 不用取：它的列文件由 research.chain.bars 一直转到最新")
    if not first <= last < datetime.now(UTC).date():
        raise AlignError("日期范围不对：结束那天要已经过完（UTC）")
    start, end = day_range(first)[0], day_range(last)[1]
    spans = [(max(a, start), end if b is None else min(b, end)) for a, b in info.get("members", [[start, end]])]  # fmt: skip
    spans = [(a, b) for a, b in spans if a < b]
    if not spans:
        # 旧的那份也不能留：回测会当它这段时间有行情。没有目录，回测知道它不在名单里
        shutil.rmtree(recorded_from_path(root / "align/col", info).parent, ignore_errors=True)
        return {"bars": 0, "funding": 0, "note": "这段时间不在名单里，不用取，旧的列文件也删了"}
    parts = [convert(client, root, info, a, b) for a, b in spans]
    note = parts[0][2]
    bars, funding = ({k: np.concatenate([p[i][k] for p in parts]) for k in parts[0][i]} for i in (0, 1))  # fmt: skip
    # 标记先删，最后才写：中途断掉就当整份是借的，不会拿旧的日期给新的列文件作保
    mark = recorded_from_path(root / "align/col", info)
    mark.unlink(missing_ok=True)
    write_dataset(mark.parent / "bars", bars)
    write_dataset(mark.parent / "funding", funding)
    if note:
        mark.write_text(note["recorded_from"])
    return {"bars": len(bars["open_time_ns"]), "funding": len(funding["rate"])} | note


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

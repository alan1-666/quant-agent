"""用币安的价格和成交量替代 Hyperliquid 的，误差有多大。

    python -m research.data.hl_proxy --coin BTC          # 联网，约 10 秒；录过 1 分钟线的话一起比

两边同一时间的 K 线逐根比：收益率相关、价差、价差的变化，以及同一个动量规则在两边各算一遍的结果。
成交量比两样：两家之比稳不稳、是不是一起放大缩小。只报数，不判达标。
价格不达标退出码 3。阈值 2026-12-22 定，理由见 docs/notes/hyperliquid-backtest.md。
公开接口每个周期最多给 5,000 根，所以周期越长能核对得越早：1 小时约 7 个月，4 小时约 2 年，日线全部。
"""

import argparse
import sys
import time
from datetime import UTC, datetime
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.data.hyperliquid import URL

MS = {"1m": 60_000, "1h": 3_600_000, "4h": 14_400_000, "1d": 86_400_000}
START = 1_704_067_200_000  # 2024-01-01，回测数据的起点
MIN_CORR_1H = 0.999
MAX_HELD_STD = 6.5  # 基点。吃一次单的成本：手续费 4.5 加滑点 2


def compare(a: np.ndarray, b: np.ndarray, day: int) -> dict[str, float]:
    """a、b 是同一批时间上的收盘价，b 是替代的那个。day 是一天有多少根。价差的单位是基点。"""
    basis = (a / b - 1) * 1e4
    held = np.abs(basis[day:] - basis[:-day])
    return {
        "corr": float(np.corrcoef(np.diff(np.log(a)), np.diff(np.log(b)))[0, 1]),
        "median": float(np.median(basis)),
        "p01": float(np.quantile(basis, 0.01)),
        "p99": float(np.quantile(basis, 0.99)),
        "abs_p99": float(np.quantile(np.abs(basis), 0.99)),
        "max": float(np.abs(basis).max()),
        # 持仓一天的盈亏误差：开仓和平仓时的价差如果一样，就完全抵消
        "held_std": float((basis[day:] - basis[:-day]).std()),
        "held_p99": float(np.quantile(held, 0.99)),
    }


def volumes(a: np.ndarray, b: np.ndarray) -> dict[str, float]:
    """a、b 是同一批时间上的成交量（币的数量），b 是替代的那个。相关按对数算，免得被几根天量带着走。

    只看两边都有成交的：有一边是 0 的，比例和对数都没有意义。
    """
    both = (a > 0) & (b > 0)
    ratio = a[both] / b[both]
    return {
        "median": float(np.median(ratio)),
        "p05": float(np.quantile(ratio, 0.05)),
        "p95": float(np.quantile(ratio, 0.95)),
        "corr": float(np.corrcoef(np.log(a[both]), np.log(b[both]))[0, 1]),
    }


def problems(stats: dict[str, dict[str, float]]) -> list[str]:
    """周期 → compare 的结果。返回不达标的地方。1 分钟线只作参考，不判。"""
    out = []
    if not stats["1h"]["corr"] >= MIN_CORR_1H:
        out.append(f"1 小时收益率相关 {stats['1h']['corr']:.4f}，低于 {MIN_CORR_1H}")
    for interval in ("1h", "4h", "1d"):
        if not stats[interval]["held_std"] <= MAX_HELD_STD:
            out.append(
                f"{interval}：持仓一天的误差标准差 {stats[interval]['held_std']:.1f} 个基点，"
                f"超过 {MAX_HELD_STD}"
            )
    return out


def momentum(signal: np.ndarray, price: np.ndarray, lookback: int) -> tuple[np.ndarray, float]:
    """种子策略的方向：和 lookback − 1 根之前比。返回方向和累计对数收益（不含成本）。"""
    side = np.sign(signal[lookback - 1 :] - signal[: -lookback + 1])
    return side, float((side[:-1] * np.diff(np.log(price[lookback - 1 :]))).sum())


def fetch(client: httpx.Client, coin: str, interval: str, now: int) -> pl.DataFrame:
    start = max(START, now - 5_000 * MS[interval])
    req = {"coin": coin, "interval": interval, "startTime": start, "endTime": now}
    r = client.post(URL, json={"type": "candleSnapshot", "req": req}).raise_for_status().json()
    closed = [x for x in r if x["T"] < now]
    return pl.DataFrame({"t": [x["t"] for x in closed], "hl": [float(x["c"]) for x in closed], "hl_volume": [float(x["v"]) for x in closed]})  # fmt: skip


def fetch_binance(client: httpx.Client, coin: str, interval: str, t: pl.Series) -> pl.DataFrame:
    rows, start, end = [], int(t.min()), int(t.max())
    while start <= end:
        page = client.get(
            "https://fapi.binance.com/fapi/v1/klines",
            params={"symbol": f"{coin}USDT", "interval": interval, "limit": 1500,
                    "startTime": start, "endTime": end},
        ).raise_for_status().json()  # fmt: skip
        if not page:
            break
        rows += page
        start = page[-1][0] + 1
    return pl.DataFrame({"t": [x[0] for x in rows], "bn": [float(x[4]) for x in rows], "bn_volume": [float(x[5]) for x in rows]})  # fmt: skip


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--coin", required=True)
    p.add_argument("--root", type=Path, default=Path("data"))
    args = p.parse_args(argv)
    now = int(time.time() * 1000)
    recorded = sorted((args.root / "lake/hyperliquid/klines_1m" / args.coin).glob("*.parquet"))
    print(
        "| 周期 | 起点 | 根数 | 收益率相关 | 价差中位 | 1%～99% | 最大 | 持仓一天的误差（标准差 / 99%） "
        "| 成交量之比中位 | 5%～95% | 成交量相关 |"
    )
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    stats = {}
    with httpx.Client(timeout=30) as client:
        for interval in ("1m", "1h", "4h", "1d"):
            if interval != "1m":
                ours = fetch(client, args.coin, interval, now)
            elif recorded:
                ours = pl.concat([pl.read_parquet(f) for f in recorded]).select(
                    pl.col("open_time_ms").alias("t"),
                    pl.col("close").cast(pl.Float64).alias("hl"),
                    pl.col("volume").cast(pl.Float64).alias("hl_volume"),
                )
            else:
                continue
            both = ours.join(fetch_binance(client, args.coin, interval, ours["t"]), on="t").sort(
                "t"
            )
            a, b = both["hl"].to_numpy(), both["bn"].to_numpy()
            s = stats[interval] = compare(a, b, 86_400_000 // MS[interval])
            v = volumes(both["hl_volume"].to_numpy(), both["bn_volume"].to_numpy())
            since = datetime.fromtimestamp(both["t"][0] / 1000, UTC).date()
            print(
                f"| {interval} | {since} | {len(both)} | {s['corr']:.4f} | {s['median']:.1f} "
                f"| {s['p01']:.1f}～{s['p99']:.1f} | {s['max']:.1f} "
                f"| {s['held_std']:.1f} / {s['held_p99']:.1f} "
                f"| {v['median']:.3f} | {v['p05']:.3f}～{v['p95']:.3f} | {v['corr']:.2f} |"
            )
            if interval in ("1h", "4h"):
                n = 7 * 86_400_000 // MS[interval]
                real, pnl_real = momentum(a, a, n)
                proxy, pnl_proxy = momentum(b, b, n)
                rules = (interval, float((real == proxy).mean()), pnl_real, pnl_proxy)
                print(
                    "一周动量，{}：方向一致 {:.2%}，累计收益 真实 {:.2%}、替代 {:.2%}".format(
                        *rules
                    ),
                    flush=True,
                )
    if not recorded:
        print("1 分钟线没有比：本机没有录制的，录制在研究机上")
    bad = problems(stats)
    if bad:
        print("不达标，这个品种不能用替代价格：", *bad, sep="\n")
        sys.exit(3)
    print("达标：持仓 1 小时以上的策略可以用替代价格")


if __name__ == "__main__":
    main()

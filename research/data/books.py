"""股票合约的盘口快照：币安前 50 档，Hyperliquid 股票区前 20 档（接口固定给这么多）。顺带每天存一份交易时段。

    python -m research.data.books        # 两家各取一轮，追加到当天的文件。有问题退出码 3

分钟线里没有买卖价差，盘口过了就查不到，所以要自己录。由定时器每 10 分钟跑一次，漏了的一轮不补。

目录（在 data/ 下，不进仓库）：
    data/lake/books/<binance_um|hyperliquid_xyz>/<UTC 日期>.parquet
    data/lake/books/state.json                                    上一轮的时间和问题
    data/lake/schedule/<UTC 日期>.json                            币安 tradingSchedule 的原样返回

只记最优价不够：两家都有一半以上的品种，最优那一档不到 200 美元。
"""

import argparse
import json
import sys
import time
from collections.abc import Callable
from pathlib import Path

import httpx
import polars as pl

from research.data import binance
from research.data import hyperliquid as hl

LEVELS = 50  # 只管币安：5 到 50 档的权重都是 2，它的档位碎，少了凑不够一单
LIMIT_S = 200  # 一家最多取这么久。两家加起来，连同最后一次重试，不超过单元的 9 分钟

SCHEMA = {
    "time_ms": pl.Int64, "symbol": pl.String,  # 收到这份快照的时刻，按本机时钟
    "venue_ms": pl.Int64,  # 交易所标的时间。币安给的是盘口上次变动的时间，冷门的能早半小时
    # 只有 Hyperliquid 有：接口给的冲击价（吃掉一定金额的均价）和预言机价（资金费按它结算）
    "impact_bid": pl.String, "impact_ask": pl.String, "oracle": pl.String,
    "bid_px": pl.List(pl.String), "bid_sz": pl.List(pl.String),
    "ask_px": pl.List(pl.String), "ask_sz": pl.List(pl.String),
}  # fmt: skip

One = Callable[[str], dict]


def call(client: httpx.Client, url: str, **kw) -> object:
    r = binance.fetch(client, url, tries=3, **kw)
    if r.status_code == 403:  # 币安的防火墙拦人时回这个，和限频一样不能接着要
        raise binance.RateLimited(f"{r.url.host} 返回 403，被防火墙拦了")
    return r.raise_for_status().json()


def _row(venue_ms: int, bids: list, asks: list, **extra) -> dict:
    return {
        "venue_ms": venue_ms, **extra,
        "bid_px": [p for p, _ in bids], "bid_sz": [q for _, q in bids],
        "ask_px": [p for p, _ in asks], "ask_sz": [q for _, q in asks],
    }  # fmt: skip


def binance_um(client: httpx.Client) -> tuple[list[str], One]:
    info = call(client, f"{binance.REST}/exchangeInfo")
    names = [s["symbol"] for s in info["symbols"] if s["contractType"] == "TRADIFI_PERPETUAL" and s["status"] == "TRADING"]  # fmt: skip

    def one(name: str) -> dict:
        d = call(client, f"{binance.REST}/depth", params={"symbol": name, "limit": LEVELS})
        return _row(d["T"], d["bids"], d["asks"])

    return names, one


def hyperliquid_xyz(client: httpx.Client) -> tuple[list[str], One]:
    def post(body: dict) -> object:
        return call(client, hl.URL, method="POST", json=body)

    meta, ctxs = post({"type": "metaAndAssetCtxs", "dex": "xyz"})
    live = {u["name"]: c for u, c in zip(meta["universe"], ctxs, strict=True) if not u.get("isDelisted")}  # fmt: skip

    def one(name: str) -> dict:
        d, ctx = post({"type": "l2Book", "coin": name}), live[name]
        bids, asks = ([(x["px"], x["sz"]) for x in side] for side in d["levels"])
        impact = ctx["impactPxs"] or (None, None)  # 没有盘口时接口给 null，下架的都是
        return _row(d["time"], bids, asks, impact_bid=impact[0], impact_ask=impact[1], oracle=ctx["oraclePx"])  # fmt: skip

    return list(live), one


VENUES = {"hyperliquid_xyz": hyperliquid_xyz, "binance_um": binance_um}


def take(venue: Callable, client: httpx.Client) -> tuple[list[dict], list[str]]:
    """取一家的一轮。一个品种失败接着取下一个；被限频或者超时就停，已经取到的照样返回。"""
    rows, problems = [], []
    stop_at = time.monotonic() + LIMIT_S
    try:
        names, one = venue(client)
        for name in names:
            if time.monotonic() > stop_at:
                raise TimeoutError(f"{LIMIT_S} 秒只取到 {len(rows)}/{len(names)} 个")
            try:
                row = one(name)
                rows.append({"time_ms": int(time.time() * 1000), "symbol": name, **row})
            except binance.RateLimited:
                raise
            except Exception as e:  # noqa: BLE001 断线、格式不对都一样处理：记下来，继续下一个
                problems.append(f"{name}：{e!r}"[:200])
    except Exception as e:  # noqa: BLE001 这一家停下，不耽误另一家
        problems.append(f"停在第 {len(rows)} 个：{e!r}"[:300])
    return rows, problems


def save_schedule(folder: Path, client: httpx.Client, now_ms: int) -> list[str]:
    """正股哪段开市，一天存一份。接口只给前后一周左右，临时休市（台风、国葬）过后就查不到了。"""
    path = folder / f"{hl._day(now_ms)}.json"
    if path.exists():
        return []
    try:
        got = call(client, f"{binance.REST}/tradingSchedule")
        got["marketSchedules"]["EQUITY"]["sessions"][0][
            "startTime"
        ]  # 格式变了要报出来，不能存个空的
    except Exception as e:  # noqa: BLE001 不耽误盘口，下一轮再试
        return [f"交易时段：{e!r}"[:300]]
    folder.mkdir(parents=True, exist_ok=True)
    part = path.with_suffix(".part")
    part.write_text(json.dumps(got))
    part.rename(path)
    return []


def record(lake: Path, client: httpx.Client, now_ms: int) -> list[str]:
    problems = []
    for name, venue in VENUES.items():
        started = time.monotonic()
        rows, bad = take(venue, client)
        if rows:
            path = lake / "books" / name / f"{hl._day(now_ms)}.parquet"
            new = pl.DataFrame(rows, schema=SCHEMA)
            both = pl.concat([pl.read_parquet(path), new]) if path.exists() else new
            hl._write(both.sort("symbol", "time_ms"), path)
        print(
            f"{name}：{len(rows)} 个品种，{time.monotonic() - started:.0f} 秒，问题 {len(bad)} 个"
        )
        problems += [f"{name} {p}" for p in bad]
    if not problems:  # 可能是被限频了，这一轮别再发请求。晚几轮存不丢东西
        problems = save_schedule(lake / "schedule", client, now_ms)
    state = lake / "books" / "state.json"
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(json.dumps({"run_ms": now_ms, "problems": problems}, ensure_ascii=False))  # fmt: skip
    return problems


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--root", type=Path, default=Path("data"))
    args = p.parse_args(argv)
    with httpx.Client(timeout=10) as client:
        problems = record(args.root / "lake", client, int(time.time() * 1000))
    for line in problems:
        print(line)
    if problems:
        sys.exit(3)


if __name__ == "__main__":
    main()

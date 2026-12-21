"""Hyperliquid 永续的行情录制：公开接口只留最近 5,000 根 1 分钟线（约 3.5 天），过期补不回来。

    python -m research.data.hyperliquid record   # 拉全部未下架永续的 1 分钟线和资金费，并进数据湖
    python -m research.data.hyperliquid check    # 离线检查：录制有没有按时跑、有没有洞。有问题退出码 3

目录（都在 data/ 下，不进仓库）：
    data/lake/hyperliquid/klines_1m/<COIN>/<UTC 日期>.parquet
    data/lake/hyperliquid/funding/<COIN>.parquet
    data/lake/hyperliquid/state.json                             上一次录制的时间和品种

价格、数量、费率原样保留成十进制字符串，和币安的数据湖一致；转整数在生成列文件时做。
"""

import argparse
import json
import sys
import time
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path

import httpx
import polars as pl

URL = "https://api.hyperliquid.xyz/info"
MINUTE_MS = 60_000
DAY_MS = 86_400_000
WINDOW_MS = 5_000 * MINUTE_MS  # 接口保留的 1 分钟线范围
# 限频是每个 IP 每分钟 1200 权重；一次 5,000 根的 K 线请求约 103，资金费约 45。
# ponytail: 固定间隔，全部品种跑一遍约 30 分钟；嫌慢再按权重算间隔
PAUSE_S = 8.0
STALE_RUN_MS = 26 * 3_600_000  # 定时器每 12 小时一次，超过 26 小时没成功就算停了
STALE_COIN_MS = (
    24 * 3_600_000
)  # 没有成交的分钟要等下一笔成交才补出来；实测冷门品种（HMSTR）末尾滞后过 7 小时

Post = Callable[[dict], object]

KLINE_SCHEMA = {
    "open_time_ms": pl.Int64, "open": pl.String, "high": pl.String, "low": pl.String,
    "close": pl.String, "volume": pl.String, "trades": pl.Int64,
}  # fmt: skip
FUNDING_SCHEMA = {"time_ms": pl.Int64, "rate": pl.String, "premium": pl.String}


def http_post(client: httpx.Client, pause_s: float = PAUSE_S) -> Post:
    def post(body: dict) -> object:
        for attempt in range(5):
            r = client.post(URL, json=body)
            if r.status_code != 429:
                time.sleep(pause_s)
                return r.raise_for_status().json()
            time.sleep(30 * (attempt + 1))
        raise RuntimeError(f"一直被限频：{body}")

    return post


# ---- 解析和合并（纯函数）----


def parse_klines(rows: list[dict], now_ms: int) -> pl.DataFrame:
    """只留已经收盘的 K 线：最后一根通常还在变。"""
    closed = [r for r in rows if r["T"] < now_ms]
    return pl.DataFrame(
        {
            "open_time_ms": [r["t"] for r in closed],
            "open": [r["o"] for r in closed],
            "high": [r["h"] for r in closed],
            "low": [r["l"] for r in closed],
            "close": [r["c"] for r in closed],
            "volume": [r["v"] for r in closed],
            "trades": [r["n"] for r in closed],
        },
        schema=KLINE_SCHEMA,
    )


def parse_funding(rows: list[dict]) -> pl.DataFrame:
    return pl.DataFrame(
        {
            "time_ms": [r["time"] for r in rows],
            "rate": [r["fundingRate"] for r in rows],
            "premium": [r["premium"] for r in rows],
        },
        schema=FUNDING_SCHEMA,
    )


def merge(old: pl.DataFrame | None, new: pl.DataFrame, key: str) -> pl.DataFrame:
    """按时间去重合并，同一时间以新拉到的为准。"""
    both = new if old is None else pl.concat([old, new])
    return both.unique(subset=key, keep="last").sort(key)


def gaps(open_time_ms: list[int]) -> list[tuple[int, int]]:
    """升序的开盘时间里缺了哪些段：[(缺的第一分钟, 缺的分钟数)]。"""
    out = []
    for a, b in zip(open_time_ms, open_time_ms[1:], strict=False):
        if b - a != MINUTE_MS:
            out.append((a + MINUTE_MS, (b - a) // MINUTE_MS - 1))
    return out


# ---- 落盘 ----


def _write(df: pl.DataFrame, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    df.write_parquet(tmp)
    tmp.rename(path)  # 写完再改名：中途断掉不会留下半个文件


def _day(ms: int) -> str:
    return datetime.fromtimestamp(ms / 1000, UTC).strftime("%Y-%m-%d")


def store_klines(lake: Path, coin: str, df: pl.DataFrame) -> int:
    """按 UTC 日期分文件并进数据湖，返回新增的根数。"""
    added = 0
    for (day_start,), part in df.group_by(pl.col("open_time_ms") // DAY_MS * DAY_MS):
        path = lake / "klines_1m" / coin / f"{_day(day_start)}.parquet"
        old = pl.read_parquet(path) if path.exists() else None
        merged = merge(old, part, "open_time_ms")
        added += len(merged) - (0 if old is None else len(old))
        _write(merged, path)
    return added


def load_times(lake: Path, coin: str) -> list[int]:
    files = sorted((lake / "klines_1m" / coin).glob("*.parquet"))
    return [t for f in files for t in pl.read_parquet(f, columns=["open_time_ms"])["open_time_ms"]]


# ---- 录制 ----


def record(lake: Path, post: Post, now_ms: int, coins: list[str] | None = None) -> dict:
    """一个品种失败不影响其它品种；失败的记进 state.json，由 check 报出来。"""
    if coins is None:
        universe = post({"type": "meta"})["universe"]
        coins = [u["name"] for u in universe if not u.get("isDelisted")]
    failed: dict[str, str] = {}
    added = 0
    for coin in coins:
        try:
            req = {
                "coin": coin,
                "interval": "1m",
                "startTime": now_ms - WINDOW_MS,
                "endTime": now_ms,
            }
            added += store_klines(
                lake, coin, parse_klines(post({"type": "candleSnapshot", "req": req}), now_ms)
            )
            _record_funding(lake, coin, post, now_ms)
        except Exception as e:  # noqa: BLE001 网络、限频、格式不对都一样处理：记下来，继续下一个
            failed[coin] = repr(e)[:200]
    state = {"run_ms": now_ms, "coins": coins, "failed": failed, "added": added}
    path = lake / "state.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(state, ensure_ascii=False))
    return state


def _record_funding(lake: Path, coin: str, post: Post, now_ms: int) -> None:
    """资金费从上次录到的地方接着拉；第一次只拉最近 3.5 天。

    ponytail: 更早的历史接口一直留着（BTC 从 2023-05 起），要回测某个品种时再单独补，不在每天的录制里拉
    """
    path = lake / "funding" / f"{coin}.parquet"
    old = pl.read_parquet(path) if path.exists() else None
    start = now_ms - WINDOW_MS if old is None else int(old["time_ms"].max()) + 1
    while True:
        rows = post({"type": "fundingHistory", "coin": coin, "startTime": start})
        if rows:
            old = merge(old, parse_funding(rows), "time_ms")
            start = rows[-1]["time"] + 1
        if len(rows) < 500:  # 一页最多 500 条
            break
    if old is not None:
        _write(old, path)


# ---- 检查 ----


def check(lake: Path, now_ms: int) -> list[str]:
    """返回问题列表，空表示正常。只读本地文件，不联网。"""
    path = lake / "state.json"
    if not path.exists():
        return ["还没有录制过"]
    state = json.loads(path.read_text())
    problems = []
    if now_ms - state["run_ms"] > STALE_RUN_MS:
        problems.append(f"上次录制是 {(now_ms - state['run_ms']) // 3_600_000} 小时前")
    for coin, why in state["failed"].items():
        problems.append(f"{coin}：上次录制失败，{why}")
    for coin in state["coins"]:
        if coin in state["failed"]:
            continue
        times = load_times(lake, coin)
        if not times:
            problems.append(f"{coin}：没有数据")
            continue
        for first, n in gaps(times):
            at = datetime.fromtimestamp(first / 1000, UTC).strftime("%Y-%m-%d %H:%M")
            problems.append(f"{coin}：从 {at}（UTC）起缺 {n} 根")
        if state["run_ms"] - times[-1] > STALE_COIN_MS:
            problems.append(
                f"{coin}：最后一根比录制时间早 {(state['run_ms'] - times[-1]) // 3_600_000} 小时"
            )
    return problems


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("command", choices=["record", "check"])
    p.add_argument("--root", type=Path, default=Path("data"))
    p.add_argument("--coins", help="逗号分隔；不给就录全部未下架的永续")
    args = p.parse_args(argv)
    lake = args.root / "lake" / "hyperliquid"
    now_ms = int(time.time() * 1000)
    if args.command == "record":
        with httpx.Client(timeout=60) as client:
            state = record(
                lake, http_post(client), now_ms, args.coins.split(",") if args.coins else None
            )
        print(
            f"品种 {len(state['coins'])}，新增 K 线 {state['added']} 根，失败 {len(state['failed'])}"
        )
    problems = check(lake, now_ms)
    for line in problems:
        print(line)
    if problems:
        sys.exit(3)
    print("检查通过：没有洞，录制按时")


if __name__ == "__main__":
    main()

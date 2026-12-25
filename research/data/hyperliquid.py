"""Hyperliquid 永续：行情录制，以及三年回测用的数据（价格和成交量用币安替代，资金费用真实的）。

最近的日子用录制的行情回测，由 research.align.fetch 转，不在这里。

公开接口只留最近 5,000 根 1 分钟线（约 3.5 天），过期补不回来，所以要自己录。

    python -m research.data.hyperliquid record   # 拉全部未下架永续的 1 分钟线和资金费，并进数据湖
    python -m research.data.hyperliquid check    # 离线检查：录制有没有按时跑、有没有洞。有问题退出码 3
    python -m research.data.hyperliquid backfill --from 2024-01        # 补资金费的全部历史，存品种精度
    python -m research.data.hyperliquid convert  --from 2024-01 --to 2026-11   # 生成回测数据和品种信息

record 和 check 加上 --dex xyz，录的就是 trade.xyz 部署的股票区（HIP-3），目录换成 lake/hyperliquid_xyz/，
品种名带前缀（xyz:TSLA）。两边各录各的，互不影响。

backfill 和 convert 只处理 config/instruments.json 里登记过的品种；backfill 也可以用 --coins 指定。

目录（都在 data/ 下，不进仓库）：
    data/lake/hyperliquid/klines_1m/<COIN>/<UTC 日期>.parquet
    data/lake/hyperliquid/funding/<COIN>.parquet
    data/lake/hyperliquid/state.json                             上一次录制的时间和品种
    data/lake/hyperliquid/meta.json                              品种的数量精度（szDecimals）
    data/col/hyperliquid/<COIN>/<bars|funding>/                  列文件，价格来自币安

价格、数量、费率原样保留成十进制字符串，和币安的数据湖一致；转整数在生成列文件时做。
"""

import argparse
import json
import sys
import time
from collections.abc import Callable
from datetime import UTC, datetime
from decimal import Decimal
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.data import binance
from research.data.binance import DataError, to_fixed
from research.data.colfile import write_dataset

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


def record(
    lake: Path, post: Post, now_ms: int, coins: list[str] | None = None, dex: str = ""
) -> dict:
    """一个品种失败不影响其它品种；失败的记进 state.json，由 check 报出来。"""
    quiet: list[str] = []
    if coins is None:
        meta, ctxs = post({"type": "metaAndAssetCtxs", "dex": dex})
        live = [(u["name"], c) for u, c in zip(meta["universe"], ctxs, strict=True) if not u.get("isDelisted")]  # fmt: skip
        coins = [name for name, _ in live]
        # 24 小时没有一笔成交：K 线停在那里是正常的。冷门股票在周末和假日会这样
        quiet = [name for name, c in live if float(c["dayNtlVlm"]) == 0]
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
    state = {"run_ms": now_ms, "coins": coins, "quiet": quiet, "failed": failed, "added": added}
    path = lake / "state.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(state, ensure_ascii=False))
    return state


def _record_funding(
    lake: Path, coin: str, post: Post, now_ms: int, start: int | None = None
) -> None:
    """资金费从上次录到的地方接着拉；第一次只拉最近 3.5 天。更早的由 backfill 给 start 来补。"""
    path = lake / "funding" / f"{coin}.parquet"
    old = pl.read_parquet(path) if path.exists() else None
    if start is None:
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
        quiet = coin in state.get("quiet", [])
        if not times:
            if not quiet:  # 刚上架、还没有人成交的不算
                problems.append(f"{coin}：没有数据")
            continue
        for first, n in gaps(times):
            at = datetime.fromtimestamp(first / 1000, UTC).strftime("%Y-%m-%d %H:%M")
            problems.append(f"{coin}：从 {at}（UTC）起缺 {n} 根")
        if not quiet and state["run_ms"] - times[-1] > STALE_COIN_MS:
            problems.append(
                f"{coin}：最后一根比录制时间早 {(state['run_ms'] - times[-1]) // 3_600_000} 小时"
            )
    return problems


# ---- 回测数据：币安的价格 + Hyperliquid 的资金费 ----


def tick_size(price: Decimal, sz_decimals: int) -> Decimal:
    """官方规则：最多 5 位有效数字，且不超过 6 − szDecimals 位小数；整数价格总是允许。"""
    by_figures = Decimal(1).scaleb(price.adjusted() - 4)
    return max(min(by_figures, Decimal(1)), Decimal(1).scaleb(sz_decimals - 6))


def proxy_bars(frames: list[pl.DataFrame], sz_decimals: int, label: str) -> tuple[dict, Decimal]:
    """币安的 1 分钟线，价格四舍五入到 Hyperliquid 的最小变动。返回列和用到的最小变动。

    ponytail: 最小变动随价格变，这里整段用最高价对应的那个（最粗，偏保守）。BTC 在 1 万以上、
    ETH 在 1 千到 1 万之间都是同一个值，2024 年以来没跨过；换品种时如果跨了，低价那段会偏粗。
    """
    bars = binance.build_bars(frames, 8, label)  # 先按 8 位小数精确读进来
    tick = tick_size(Decimal(int(bars["high"].max())).scaleb(-8), sz_decimals)
    step, unit = int(tick.scaleb(8)), 10 ** (8 - (6 - sz_decimals))
    for k in ("open", "high", "low", "close"):
        bars[k] = (bars[k] + step // 2) // step * step // unit
    return bars, tick


def funding_columns(
    df: pl.DataFrame, index: pl.DataFrame, price_exp: int, first_ns: int, last_ns: int, label: str
) -> dict:
    """资金费记录 → 列。只取 K 线覆盖的范围。

    结算时间一般在整点后几毫秒，个别会晚到十几分钟（2025-07-19 有一次）：都往前对齐到整分钟，不改到整点。
    费率最多 10 位小数，这里存 8 位，四舍五入；实测 BTC、ETH 三年累计差不到百万分之二。
    官方用现货预言机价格结算（不是标记价格）。历史预言机价格拿不到，用币安现货指数那个整点的价格代替，
    2026-12-23 实测两者平均差 0.5 到 1.7 个基点。
    """
    minute = df["time_ms"].to_numpy() // MINUTE_MS * MINUTE_MS
    if (np.diff(minute) <= 0).any():
        raise DataError(f"{label}：结算时间有重复或乱序")
    # 官方偶尔漏一次（2024-08-15 13:00 没有记录），连着漏就是数据不全
    if (np.diff(minute) > 2 * 3_600_000).any():
        raise DataError(f"{label}：有超过两小时没有记录，先跑 backfill")
    time_ns = minute * 1_000_000
    keep = (time_ns >= first_ns) & (time_ns <= last_ns)
    if not keep.any() or time_ns[keep][0] - first_ns > 2 * 3_600_000_000_000:
        raise DataError(f"{label}：开头缺资金费，先跑 backfill")
    if last_ns - time_ns[keep][-1] > 2 * 3_600_000_000_000:
        raise DataError(f"{label}：末尾缺资金费，先跑 backfill")
    rate = (to_fixed(df["rate"], 10) + 50) // 100
    hour = minute[keep] // binance.HOUR_MS * binance.HOUR_MS
    index = index.filter(pl.col("open_time_ms").is_in(hour.tolist()))
    if index["open_time_ms"].to_list() != np.unique(hour).tolist():
        raise DataError(f"{label}：有的整点没有指数价格，先跑 binance settle")
    price = binance.round_price(index["open"], price_exp)
    at = np.searchsorted(index["open_time_ms"].to_numpy(), hour)
    return {"funding_time_ns": time_ns[keep], "rate": rate[keep], "price": price[at]}


def convert(root: Path, coins: dict[str, int], first: str, last: str) -> dict[str, dict]:
    """给每个品种生成列文件，并把品种信息写进 refdata.json。"""
    lake = root / "lake" / "hyperliquid"
    sizes = json.loads((lake / "meta.json").read_text())
    entries, rows = [], {}
    for coin, instrument_id in coins.items():
        # ponytail: 名字直接加 USDT；kPEPE 这类 1000 倍合约要换算单位，用到时再说
        source = f"{coin}USDT"
        frames = [
            pl.read_parquet(binance.lake_path(root, "klines_1m", source, m))
            for m in binance.months(first, last)
        ]
        bars, tick = proxy_bars(frames, sizes[coin], f"{coin}（币安 {source}）")
        t = bars["open_time_ns"]
        funding = funding_columns(
            pl.read_parquet(lake / "funding" / f"{coin}.parquet"),
            pl.read_parquet(root / "lake/binance_um/index_1h" / f"{source}.parquet"),
            6 - sizes[coin], int(t[0]), int(t[-1]) + MINUTE_MS * 1_000_000, f"{coin} 资金费",
        )  # fmt: skip
        out = root / "col" / "hyperliquid" / coin
        write_dataset(out / "bars", bars)
        write_dataset(out / "funding", funding)
        rows[coin] = {"bars": len(t), "funding": len(funding["rate"])}
        entries.append({
            "id": instrument_id, "venue": "hyperliquid", "kind": "perp", "symbol": coin,
            "price_exp": 6 - sizes[coin], "qty_exp": sizes[coin],
            "tick": f"{tick:f}", "lot": f"{Decimal(1).scaleb(-sizes[coin]):f}", "min_notional": "10",
            "maker_fee": "0.00015", "taker_fee": "0.00045", "slippage": "0.0002",
            "price_from": f"binance_um/{source}",
        })  # fmt: skip
    binance.save_refdata(root, entries)
    return rows


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("command", choices=["record", "check", "backfill", "convert"])
    p.add_argument("--root", type=Path, default=Path("data"))
    p.add_argument(
        "--coins", help="逗号分隔；不给的话，record 录全部未下架的永续，backfill 补登记过的品种"
    )
    p.add_argument("--dex", default="", help="第三方部署的永续市场，比如 xyz；不给就是默认的那个")
    p.add_argument("--from", dest="first", default="2024-01", help="起始月份")
    p.add_argument("--to", dest="last", help="结束月份，convert 要给")
    args = p.parse_args(argv)
    if args.dex and args.command not in ("record", "check"):
        p.error("--dex 只有 record 和 check 能用")
    lake = args.root / "lake" / ("hyperliquid" + (f"_{args.dex}" if args.dex else ""))
    now_ms = int(time.time() * 1000)
    if args.command in ("backfill", "convert"):
        # 录制的那台机器上没有 config 目录，在那边补资金费要给 --coins
        given = args.command == "backfill" and args.coins
        coins = given.split(",") if given else json.loads(Path("config/instruments.json").read_text())["hyperliquid"]  # fmt: skip
        if args.command == "convert":
            if not args.last:
                p.error("convert 要给 --to")
            print(convert(args.root, coins, args.first, args.last))
            return
        start = int(datetime.strptime(args.first, "%Y-%m").replace(tzinfo=UTC).timestamp() * 1000)
        with httpx.Client(timeout=60) as client:
            post = http_post(client, pause_s=2.5)
            sizes = {u["name"]: u["szDecimals"] for u in post({"type": "meta"})["universe"]}
            lake.mkdir(parents=True, exist_ok=True)
            (lake / "meta.json").write_text(json.dumps(sizes))
            for coin in coins:
                _record_funding(lake, coin, post, now_ms, start)
                print(coin, "资金费补完", flush=True)
        return
    if args.command == "record":
        with httpx.Client(timeout=60) as client:
            coins = args.coins.split(",") if args.coins else None
            state = record(lake, http_post(client), now_ms, coins, args.dex)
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

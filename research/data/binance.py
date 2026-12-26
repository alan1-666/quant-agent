"""币安 U 本位永续的历史数据：下载 → 数据湖（Parquet）→ 回测用的列文件，以及 refdata.json。

    python -m research.data.binance download --symbol BTCUSDT --from 2024-01 --to 2024-12
    python -m research.data.binance settle   --symbol BTCUSDT --from 2024-01 --to 2024-12
    python -m research.data.binance convert  --symbol BTCUSDT --from 2024-01 --to 2024-12
    python -m research.data.binance refdata  --exchange-info exchangeInfo.json
    python -m research.data.binance universe --dry-run    # 名单里的几十个币，见 members.py

目录（都在 data/ 下，不进仓库）：
    data/raw/binance_um/<klines_1m|funding>/<SYMBOL>/<文件名>.zip   官方原始文件，校验过 sha256
    data/lake/binance_um/<klines_1m|funding>/<SYMBOL>/<月份>.parquet
    data/lake/binance_um/<funding_mark|index_1h>/<SYMBOL>.parquet    资金费结算用的价格，来自 REST
    data/col/binance_um/<SYMBOL>/<bars|funding>/                     列文件
    data/refdata.json

价格在列文件里是整数（真实值 × 10^price_exp），转换时逐行核对没有丢精度。
"""

import argparse
import hashlib
import io
import json
import time
import zipfile
from collections.abc import Callable
from datetime import UTC, datetime
from decimal import Decimal
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.data.colfile import write_dataset

BASE = "https://data.binance.vision/data/futures/um/monthly"
REST = "https://fapi.binance.com/fapi/v1"
MINUTE_MS = 60_000
HOUR_MS = 3_600_000
REST_GAP_S = 0.7  # 两次 REST 请求至少隔这么久，见 rest()
IDLE_TAIL_MIN = 120  # 见 check_traded()
RATE_EXP = 8  # 资金费率和费率类的数都放大 10^8，和 C++ 的 Money 一致

COMPLETE = ("BTCUSDT", "ETHUSDT")  # 有从头到尾的完整历史，不按名单的月份切

KLINE_COLUMNS = [
    "open_time", "open", "high", "low", "close", "volume", "close_time",
    "quote_volume", "count", "taker_buy_volume", "taker_buy_quote_volume", "ignore",
]  # fmt: skip
FUNDING_COLUMNS = ["calc_time", "funding_interval_hours", "last_funding_rate"]


class DataError(Exception):
    """数据不符合预期：校验值不对、有洞、有重复、精度对不上。"""


class RateLimited(Exception):
    """被币安限频或封 IP。要整个停下：接着发请求只会封得更久。"""


# ---- 下载 ----


def fetch(client: httpx.Client, url: str, params: dict | None = None, method: str = "GET", tries: int = 5, json: dict | None = None) -> httpx.Response:  # fmt: skip
    """断线和 5xx 隔一会儿重试；429 和 418 立刻抛 RateLimited，不重试。别的状态码交给调用方判断。"""
    for attempt in range(tries):
        if attempt:
            time.sleep(2**attempt)
        try:
            r = client.request(method, url, params=params, json=json)
        except httpx.TransportError:
            if attempt == tries - 1:
                raise
            continue
        if r.status_code in (418, 429):
            wait = r.headers.get("Retry-After")
            when = f"{wait} 秒后再来" if wait else "没说要等多久，至少等 5 分钟再来"
            what = "IP 被封了" if r.status_code == 418 else "请求太频繁"
            raise RateLimited(f"{r.url.host} 返回 {r.status_code}（{what}），{when}。已经下好的不会丢，到时候重跑同一条命令")  # fmt: skip
        if r.status_code < 500:
            break
    return r


_last_rest = 0.0


def rest(client: httpx.Client, url: str, params: dict) -> httpx.Response:
    """REST 请求，自己限频。上限有两条：资金费率接口每 5 分钟 500 次，其余按权重每分钟 2400。

    固定隔 0.7 秒：5 分钟 428 次；一次 1000 根的 K 线权重是 5，每分钟不到 430。两条都碰不到。
    同一个 IP 上别的程序也在用额度，所以再看一眼返回头，这一分钟用过一半就歇到下一分钟。
    """
    global _last_rest
    time.sleep(max(0.0, _last_rest + REST_GAP_S - time.monotonic()))
    r = fetch(client, url, params)
    _last_rest = time.monotonic()
    if int(r.headers.get("X-MBX-USED-WEIGHT-1M", 0)) > 1200:
        time.sleep(60 - time.time() % 60)
    return r


def source_url(kind: str, symbol: str, month: str) -> str:
    if kind == "klines_1m":
        return f"{BASE}/klines/{symbol}/1m/{symbol}-1m-{month}.zip"
    if kind == "funding":
        return f"{BASE}/fundingRate/{symbol}/{symbol}-fundingRate-{month}.zip"
    raise ValueError(kind)


def verify(content: bytes, checksum_text: str, name: str) -> None:
    """checksum_text 是官方 .CHECKSUM 文件的内容：`<sha256>  <文件名>`。"""
    expected = checksum_text.split()[0]
    actual = hashlib.sha256(content).hexdigest()
    if actual != expected:
        raise DataError(f"{name}：sha256 是 {actual}，官方给的是 {expected}")


def download(client: httpx.Client, root: Path, kind: str, symbol: str, month: str) -> Path:
    """下载一个月的原始文件并校验。已经有了就跳过（落盘前校验过，所以存在即可信）。"""
    url = source_url(kind, symbol, month)
    path = root / "raw" / "binance_um" / kind / symbol / url.rsplit("/", 1)[1]
    if path.exists():
        return path
    r = fetch(client, url)
    if r.status_code == 404:
        raise DataError(f"数据站上没有 {path.name}")
    content = r.raise_for_status().content
    verify(content, fetch(client, url + ".CHECKSUM").raise_for_status().text, path.name)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    tmp.write_bytes(content)
    tmp.rename(path)  # 写完再改名：中途断掉不会留下半个文件
    return path


# ---- 资金费结算用的价格 ----


def _month_ms(month: str) -> int:
    return int(datetime.strptime(month, "%Y-%m").replace(tzinfo=UTC).timestamp() * 1000)


def month_end_ms(month: str) -> int:
    """下个月第一刻。"""
    y, m = map(int, month.split("-"))
    return _month_ms(f"{y + m // 12:04d}-{m % 12 + 1:02d}")


def pages(client: httpx.Client, url: str, params: dict, time_of: Callable, start: int, end: int) -> list:  # fmt: skip
    """从 start 到 end（含）按时间往后翻页。"""
    out = []
    while start <= end:
        rows = rest(client, url, {**params, "startTime": start, "endTime": end, "limit": 1000}).raise_for_status().json()  # fmt: skip
        out += rows
        if len(rows) < 1000:
            break
        start = time_of(rows[-1]) + 1
    return out


def fetch_settle_prices(client: httpx.Client, root: Path, symbol: str, first: str, last: str) -> dict:  # fmt: skip
    """一段连续月份的结算价格。"""
    return fetch_settle_spans(client, root, symbol, [(first, last)])


def fetch_settle_spans(client: httpx.Client, root: Path, symbol: str, spans: list[tuple[str, str]]) -> dict:  # fmt: skip
    """两种结算价格，都不在月度文件里。spans 是几段（起始月份，结束月份），含两头。

    funding_mark：每次结算实际用的标记价格，币安自己的资金费用它。
    index_1h：现货指数价格每小时的开盘价，用来代替 Hyperliquid 的预言机价格。
    标记价格的 K 线文件不能用：缺 24 个小时，而且约两成的结算和这里差几个基点。
    """
    marks, index = [], []
    for first, last in spans:
        start, end = _month_ms(first), month_end_ms(last)  # 含结束那一刻的结算
        marks += pages(
            client, f"{REST}/fundingRate", {"symbol": symbol}, lambda r: r["fundingTime"], start, end + 1000
        )  # fmt: skip
        index += pages(
            client, f"{REST}/indexPriceKlines", {"pair": symbol, "interval": "1h"}, lambda r: r[0], start, end
        )  # fmt: skip
    folder = root / "lake" / "binance_um"
    tables = {
        "funding_mark": settle_table(marks),
        "index_1h": pl.DataFrame({"open_time_ms": [r[0] for r in index], "open": [r[1] for r in index]}),
    }  # fmt: skip
    # funding_mark 最后写：重跑时看它盖没盖住全部结算来决定要不要再取，它在就说明另一份也写好了
    for kind in ("index_1h", "funding_mark"):
        path = folder / kind / f"{symbol}.parquet"
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".part")
        tables[kind].write_parquet(tmp)
        tmp.rename(path)
    return {kind: len(df) for kind, df in tables.items()}


def settle_table(rows: list[dict]) -> pl.DataFrame:
    """fundingRate 接口的返回 → 一张表。special 标出分红的那次结算，只有股票合约有，月度文件里没有这个标记。"""
    if unknown := {r.get("rateType", "Regular") for r in rows} - {"Regular", "Special"}:
        raise DataError(f"不认识的结算类型：{'、'.join(sorted(unknown))}")
    return pl.DataFrame({
        "calc_time_ms": [r["fundingTime"] for r in rows],
        "rate": [r["fundingRate"] for r in rows],
        "mark": [r["markPrice"] for r in rows],
        "special": [r.get("rateType") == "Special" for r in rows],
    }, schema={"calc_time_ms": pl.Int64, "rate": pl.String, "mark": pl.String, "special": pl.Boolean})  # fmt: skip


def round_price(text: pl.Series, price_exp: int) -> np.ndarray:
    """结算价格有 8 位小数，四舍五入到品种的价格精度。对资金费的影响不到千万分之几。"""
    unit = 10 ** (8 - price_exp)
    return (to_fixed(text, 8) + unit // 2) // unit


# ---- 解析 ----


def _read_csv(zip_bytes: bytes, columns: list[str]) -> pl.DataFrame:
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as z:
        (name,) = z.namelist()
        raw = z.read(name)
    # 老文件没有表头，新文件有。看第一个字符是不是数字来判断。
    has_header = not raw[:1].isdigit()
    return pl.read_csv(raw, has_header=has_header, new_columns=columns, infer_schema=False)


def parse_klines(zip_bytes: bytes) -> pl.DataFrame:
    """一个月的 1 分钟线。价格和成交量保留成十进制字符串，不在这里转浮点。"""
    df = _read_csv(zip_bytes, KLINE_COLUMNS)
    return df.select(
        pl.col("open_time").cast(pl.Int64).alias("open_time_ms"),
        "open", "high", "low", "close", "volume", "quote_volume",
        pl.col("count").cast(pl.Int64).alias("trades"),
    )  # fmt: skip


def parse_funding(zip_bytes: bytes) -> pl.DataFrame:
    df = _read_csv(zip_bytes, FUNDING_COLUMNS)
    return df.select(
        pl.col("calc_time").cast(pl.Int64).alias("calc_time_ms"),
        pl.col("funding_interval_hours").cast(pl.Int64).alias("interval_hours"),
        pl.col("last_funding_rate").alias("rate"),
    )


# ---- 十进制字符串 → 整数，精确 ----


def to_fixed(text: pl.Series, exp: int) -> np.ndarray:
    """把十进制字符串精确转成整数（真实值 × 10^exp）。小数位超过 exp 就报错，绝不四舍五入。

    做法是纯字符串操作：去掉小数点、右边补 0。不经过浮点，所以没有任何舍入。
    """
    # 官方的老文件里偶尔有科学计数法（2020 年的资金费率出现过 "8.4E-7"）。
    # 用任意精度的十进制把它展开成普通写法，仍然是精确的。
    scientific = text.str.contains("[eE]")
    if scientific.any():
        plain = [f"{Decimal(t):f}" if s else t for t, s in zip(text, scientific, strict=True)]
        text = pl.Series(text.name, plain, dtype=pl.String)
    parts = text.str.split_exact(".", 1).struct.rename_fields(["whole", "frac"]).struct.unnest()
    frac = parts["frac"].fill_null("")
    too_long = frac.str.strip_chars_end("0").str.len_chars() > exp
    if too_long.any():
        bad = text.filter(too_long)[0]
        raise DataError(f"{text.name}：{bad!r} 的小数位超过 {exp} 位，转成整数会丢精度")
    digits = parts["whole"] + frac.str.slice(0, exp).str.pad_end(exp, "0")
    return digits.cast(pl.Int64).to_numpy()


# ---- 检查 ----


def check_minutes(open_time_ms: np.ndarray, label: str) -> None:
    """1 分钟线必须从头到尾一分钟一根：没有洞、没有重复、没有乱序、都落在整分钟上。"""
    if len(open_time_ms) == 0:
        raise DataError(f"{label}：没有数据")
    if (open_time_ms % MINUTE_MS != 0).any():
        raise DataError(f"{label}：有不在整分钟上的时间")
    steps = np.diff(open_time_ms)
    bad = np.flatnonzero(steps != MINUTE_MS)
    if len(bad):
        i = int(bad[0])
        kind = "重复或乱序" if steps[i] <= 0 else f"缺了 {int(steps[i]) // MINUTE_MS - 1} 分钟"
        raise DataError(f"{label}：{int(open_time_ms[i])} 之后{kind}（一共 {len(bad)} 处不连续）")


def check_traded(volume: np.ndarray, label: str) -> None:
    """下架以后官方文件里还有价格不动、成交量为 0 的 K 线，不能当成真行情。

    结尾连续 2 小时没成交、或者中间连续一天没成交，就是这种。真行情不会这样：
    BTC、ETH 从 2020 年到 2026 年，交易所停机造成的零成交最长 99 分钟。
    """
    idle = np.diff(np.flatnonzero(volume > 0), prepend=-1, append=len(volume)) - 1
    if idle[-1] >= IDLE_TAIL_MIN or idle.max() >= 1440:
        where = f"结尾连续 {idle[-1]}" if idle[-1] >= IDLE_TAIL_MIN else f"中间连续 {idle.max()}"
        raise DataError(f"{label}：{where} 分钟没有成交，多半已经下架。查到下架时刻，填进 delisted.json 的 deliveryDate")  # fmt: skip


def snap_funding_time(calc_time_ms: np.ndarray, label: str) -> np.ndarray:
    """资金费的结算时间对齐到整分钟。普通结算只有几毫秒的抖动（…800001、…600005），股票合约的分红结算
    晚一秒左右（2026 年 9 到 12 月的 106 次，最晚 1.016 秒）。偏差超过 5 秒才报错。

    除息那一刻，普通结算和分红结算挨着做，对齐以后落在同一分钟。第二次加 1 毫秒，时间仍然严格递增，
    文件和接口才能一次对一次；是不是真的一次普通、一次分红，由 build_funding 查，写列文件时去掉这 1 毫秒。
    """
    snapped = (calc_time_ms + MINUTE_MS // 2) // MINUTE_MS * MINUTE_MS
    off = np.abs(calc_time_ms - snapped)
    if len(off) and off.max() > 5_000:
        raise DataError(f"{label}：结算时间 {int(calc_time_ms[off.argmax()])} 离整分钟超过 5 秒")
    snapped[1:] += snapped[1:] == snapped[:-1]
    if (np.diff(calc_time_ms) <= 0).any() or (np.diff(snapped) <= 0).any():
        raise DataError(f"{label}：结算时间有重复或乱序")
    return snapped


# ---- 数据湖和列文件 ----


def months(first: str, last: str) -> list[str]:
    y, m = map(int, first.split("-"))
    end = tuple(map(int, last.split("-")))
    out = []
    while (y, m) <= end:
        out.append(f"{y:04d}-{m:02d}")
        y, m = (y + 1, 1) if m == 12 else (y, m + 1)
    return out


def lake_path(root: Path, kind: str, symbol: str, month: str) -> Path:
    return root / "lake" / "binance_um" / kind / symbol / f"{month}.parquet"


def to_lake(root: Path, kind: str, symbol: str, month: str, zip_path: Path) -> Path:
    """原始文件 → Parquet。数值列在湖里仍是十进制字符串，原样保留；另加一份 float 列方便研究时直接用。"""
    parse = parse_klines if kind == "klines_1m" else parse_funding
    df = parse(zip_path.read_bytes())
    numeric = (
        ["open", "high", "low", "close", "volume", "quote_volume"]
        if kind == "klines_1m"
        else ["rate"]
    )
    df = df.with_columns(pl.col(c).cast(pl.Float64).alias(f"{c}_f") for c in numeric)
    path = lake_path(root, kind, symbol, month)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    df.write_parquet(tmp)
    tmp.rename(path)  # 有这个文件就说明转完了，原始文件可以清掉
    return path


def build_bars(frames: list[pl.DataFrame], price_exp: int, label: str) -> dict[str, np.ndarray]:
    df = pl.concat(frames)
    time_ms = df["open_time_ms"].to_numpy()
    check_minutes(time_ms, label)
    columns = {"open_time_ns": time_ms * 1_000_000}
    for name in ("open", "high", "low", "close"):
        columns[name] = to_fixed(df[name], price_exp)
    columns["volume"] = df["volume"].cast(pl.Float64).to_numpy()  # 成交量只给策略算信号用，用浮点
    o, h, lo, c = (columns[k] for k in ("open", "high", "low", "close"))
    if ((h < np.maximum(o, c)) | (lo > np.minimum(o, c)) | (lo <= 0)).any():
        raise DataError(f"{label}：有 K 线的最高最低价和开收盘价对不上")
    check_traded(columns["volume"], label)
    return columns


def fill_marks(marks: pl.DataFrame, index: pl.DataFrame, label: str) -> tuple[pl.DataFrame, int]:
    """接口在 2023-10-31 之前不给标记价格，这些次用同一整点的现货指数价代替。返回补好的表和补了几次。

    2026-12-23 用之后三年的 3381 次结算比过：两者平均差 4 个基点，资金费总额差不到万分之二。
    """
    empty = marks["mark"].cast(pl.Float64, strict=False).fill_null(0) == 0
    if not empty.any():
        return marks, 0
    hour = (marks["calc_time_ms"] + MINUTE_MS // 2) // MINUTE_MS * MINUTE_MS
    price = dict(zip(index["open_time_ms"], index["open"], strict=True))
    filled = [price.get(t) if e else m for t, e, m in zip(hour, empty, marks["mark"], strict=True)]
    if None in filled:
        raise DataError(f"{label}：有的结算既没有标记价格，也没有指数价格")
    return marks.with_columns(pl.Series("mark", filled)), int(empty.sum())


def build_funding(
    frames: list[pl.DataFrame], marks: pl.DataFrame, price_exp: int, label: str
) -> dict[str, np.ndarray]:
    """费率来自官方月度文件，结算用的标记价格来自 REST。两边按结算时间对上，费率必须逐次相同。

    这个品种有过分红结算的，多一列 special：1 是分红，0 是普通资金费。没有这一列就是从来没有过。
    """
    df = pl.concat(frames)
    time_ms = snap_funding_time(df["calc_time_ms"].to_numpy(), label)
    rate = to_fixed(df["rate"], RATE_EXP)
    mark_time = snap_funding_time(marks["calc_time_ms"].to_numpy(), f"{label}（标记价格）")
    at = np.searchsorted(mark_time, time_ms)
    if (at == len(mark_time)).any() or (mark_time[at] != time_ms).any():
        raise DataError(f"{label}：有的结算没有标记价格，先跑 settle")
    if "special" not in marks.columns:  # 以前取的，那时只有加密货币
        marks = marks.with_columns(special=False)
    has_special = marks["special"].any()  # 看整个品种，不看这一段：分几段转的，各段的列要一样
    marks = marks[at]
    if (to_fixed(marks["rate"], RATE_EXP) != rate).any():
        raise DataError(f"{label}：月度文件和接口给的费率不一样")
    special = marks["special"].cast(pl.Int64).to_numpy()
    second = np.flatnonzero(time_ms % MINUTE_MS)
    if (special[second] == special[second - 1]).any():
        raise DataError(f"{label}：同一分钟结算了两次，又不是一次普通、一次分红")
    out = {
        "funding_time_ns": time_ms // MINUTE_MS * MINUTE_MS * 1_000_000,
        "rate": rate,
        "price": round_price(marks["mark"], price_exp),
    }
    return out | {"special": special} if has_special else out


def convert(root: Path, symbol: str, first: str, last: str, price_exp: int) -> dict[str, int]:
    """数据湖 → 列文件。返回各数据集的行数。"""
    span = months(first, last)
    out = root / "col" / "binance_um" / symbol
    bars = build_bars(
        [pl.read_parquet(lake_path(root, "klines_1m", symbol, m)) for m in span],
        price_exp,
        f"{symbol} K 线",
    )
    marks, filled = fill_marks(
        pl.read_parquet(root / "lake/binance_um/funding_mark" / f"{symbol}.parquet"),
        pl.read_parquet(root / "lake/binance_um/index_1h" / f"{symbol}.parquet"),
        f"{symbol} 资金费",
    )
    funding = build_funding(
        [pl.read_parquet(lake_path(root, "funding", symbol, m)) for m in span],
        marks,
        price_exp,
        f"{symbol} 资金费",
    )
    write_dataset(out / "bars", bars)
    write_dataset(out / "funding", funding)
    return {
        "bars": len(bars["open_time_ns"]),
        "funding": len(funding["rate"]),
        "marks_from_index": filled,
    }


# ---- refdata.json ----


def _decimals(text: str) -> int:
    return len(text.rstrip("0").partition(".")[2]) if "." in text else 0


def refdata_from_exchange_info(
    info: dict, ids: dict[str, int], maker_fee: str, taker_fee: str, slippage: str
) -> dict:
    """从 /fapi/v1/exchangeInfo 的返回生成 refdata.json 的内容。数值全部以十进制字符串原样传递。

    股票合约多三个字段，来自 config/stocks.csv：标的编号、一张几股、正股在哪个市场。
    """
    from research.stocks import identity  # 它反过来要用本文件的函数

    stocks = identity.load()
    by_symbol = {s["symbol"]: s for s in info["symbols"]}
    out = []
    for symbol, instrument_id in sorted(ids.items(), key=lambda kv: kv[1]):
        s = by_symbol.get(symbol)
        if s is None:
            raise DataError(f"exchangeInfo 里没有 {symbol}")
        filters = {f["filterType"]: f for f in s["filters"]}
        tick, lot = filters["PRICE_FILTER"]["tickSize"], filters["LOT_SIZE"]["stepSize"]
        # price_exp 取交易所声明的价格精度，不取 tick 的小数位：
        # BTCUSDT 现在的 tick 是 0.1，但早年的历史价格有两位小数。
        price_exp, qty_exp = s["pricePrecision"], s["quantityPrecision"]
        if _decimals(tick) > price_exp or _decimals(lot) > qty_exp:
            raise DataError(f"{symbol}：tick {tick} 或 lot {lot} 的小数位超过了声明的精度")
        if price_exp + qty_exp > 8:
            raise DataError(f"{symbol}：价格和数量的小数位加起来超过 8，名义价值没法精确表示")
        extra = {}
        if s.get("underlyingType", "").endswith("EQUITY"):
            stock = stocks.get(("binance_um", symbol))
            if stock is None:
                raise DataError(
                    f"{symbol} 是股票合约，config/stocks.csv 里没有它。先跑 python -m research.stocks.identity"
                )
            extra = {"figi": stock.figi, "units": stock.units, "market": stock.market}
        out.append({
            "id": instrument_id, "venue": "binance_um", "kind": "perp", "symbol": symbol, "price_exp": price_exp, "qty_exp": qty_exp,
            "tick": tick, "lot": lot, "min_notional": filters["MIN_NOTIONAL"]["notional"],
            "maker_fee": maker_fee, "taker_fee": taker_fee, "slippage": slippage, **extra,
        })  # fmt: skip
    return {"instruments": out}


def kept_refdata(root: Path, keep: Callable[[str], bool]) -> list[dict]:
    """refdata.json 里已有的币安品种，挑出要留着的。"""
    path = root / "refdata.json"
    old = json.loads(path.read_text())["instruments"] if path.exists() else []
    return [e for e in old if e["venue"] == "binance_um" and keep(e["symbol"])]


def save_refdata(root: Path, entries: list[dict], venue: str | None = None) -> None:
    """把一个场所的品种写进 refdata.json，替换这个场所原来的，别的场所不动。entries 可能是空的时候要写明场所。"""
    path = root / "refdata.json"
    old = json.loads(path.read_text())["instruments"] if path.exists() else []
    venues = {venue} if venue else {e["venue"] for e in entries}
    merged = sorted([e for e in old if e["venue"] not in venues] + entries, key=lambda e: e["id"])
    root.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".part")
    tmp.write_text(json.dumps({"instruments": merged}, indent=2) + "\n")
    tmp.rename(path)  # 写到一半被杀的话，下次读它就会报错，而且每次重跑都一样


# ---- 命令行 ----


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--root", type=Path, default=Path("data"))
    sub = p.add_subparsers(dest="cmd", required=True)
    for name, what in (
        ("universe", "名单里除 BTC、ETH 以外的币，只取它们在名单里的月份"),
        ("stocks", "登记过编号的股票合约，从上线那个月取到 --to"),
    ):
        u = sub.add_parser(name, help=what)
        u.add_argument("--dry-run", action="store_true", help="只列出要下多少，不下载")
        u.add_argument("--prune", action="store_true", help="一个品种转换完就删掉它的原始压缩包")
        u.add_argument("--symbol", action="append", help="只处理这个品种，可以写几次")
        u.set_defaults(last=None)
    sub.choices["stocks"].add_argument("--to", dest="last", required=True, help="如 2026-11")
    for name in ("download", "settle", "convert"):
        s = sub.add_parser(name)
        s.add_argument("--symbol", required=True)
        s.add_argument("--from", dest="first", required=True, help="起始月份，如 2024-01")
        s.add_argument("--to", dest="last", required=True)
    sub.choices["convert"].add_argument("--refdata", type=Path, help="默认 <root>/refdata.json")
    r = sub.add_parser("refdata")
    r.add_argument(
        "--exchange-info", type=Path, required=True, help="/fapi/v1/exchangeInfo 的返回，存成文件"
    )
    r.add_argument("--instruments", type=Path, default=Path("config/instruments.json"))
    r.add_argument("--maker-fee", default="0.0002")
    r.add_argument("--taker-fee", default="0.0005")
    r.add_argument("--slippage", default="0.0002")
    a = p.parse_args(argv)

    if a.cmd in ("universe", "stocks"):
        from research.data import members  # 它反过来要用本文件的函数

        members.main(a.root, a.symbol, dry_run=a.dry_run, prune=a.prune, stocks_to=a.last)
    elif a.cmd == "download":
        with httpx.Client(timeout=120, follow_redirects=True) as client:
            for month in months(a.first, a.last):
                for kind in ("klines_1m", "funding"):
                    to_lake(
                        a.root,
                        kind,
                        a.symbol,
                        month,
                        download(client, a.root, kind, a.symbol, month),
                    )
                print(month, "完成")
    elif a.cmd == "settle":
        with httpx.Client(timeout=60) as client:
            print(a.symbol, fetch_settle_prices(client, a.root, a.symbol, a.first, a.last))
    elif a.cmd == "convert":
        refdata = json.loads((a.refdata or a.root / "refdata.json").read_text())
        (info,) = [i for i in refdata["instruments"] if i["symbol"] == a.symbol]
        print(convert(a.root, a.symbol, a.first, a.last, info["price_exp"]))
    elif a.cmd == "refdata":
        ids = json.loads(a.instruments.read_text())["binance_um"]
        # 名单里别的币由 universe 命令写，它们的滑点要按成交额分档。这里原样留着
        ids = {s: ids[s] for s in COMPLETE}
        doc = refdata_from_exchange_info(
            json.loads(a.exchange_info.read_text()), ids, a.maker_fee, a.taker_fee, a.slippage
        )
        save_refdata(a.root, doc["instruments"] + kept_refdata(a.root, lambda s: s not in ids))
        print(f"写了 {len(doc['instruments'])} 个品种")


if __name__ == "__main__":
    main()

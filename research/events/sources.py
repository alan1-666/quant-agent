"""公司行动表的原料，存成 <root>/corp/<来源>.json。

    python -m research.events.sources --root data yahoo hyperliquid
    python -m research.events.sources --root data binance    # 只能在连得上币安接口的机器上跑，约 5 分钟

yahoo        正股的分红和拆股，加上折算要用的汇率。数据有版权，不进公开仓库
binance      每只股票合约哪天上线、结过哪些分红
hyperliquid  股票区的每个合约哪天上线
"""

import argparse
import json
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import UTC, datetime
from decimal import Decimal
from fractions import Fraction
from pathlib import Path

import httpx
import polars as pl

from research.data import binance as bn
from research.data import hyperliquid as hl
from research.stocks import identity

CHART = "https://query1.finance.yahoo.com/v8/finance/chart"
START = datetime(2026, 1, 1, tzinfo=UTC)  # 行情都是 2026 年的，更早的分红用不上
SUFFIX = {"US": "", "HK": ".HK", "KS": ".KS", "CG": ".SS", "TT": ".TW", "JT": ".T", "IS": ".NS"}
CURRENCIES = ("KRW", "HKD", "CNY", "TWD", "JPY", "INR", "EUR", "CAD")


def yahoo_symbol(ticker: str) -> str:
    code, _, exchange = ticker.rpartition(" ")
    if exchange == "HK":
        code = code.zfill(4)
    return code.replace("/", "-") + SUFFIX[exchange]


def parse_stock(result: dict) -> dict:
    """一只正股的返回 → 币种、分红 [除息日, 每股金额]、拆股 [除权日, 新股数, 旧股数]。日期是当地的。"""
    offset, events = result["meta"]["gmtoffset"], result.get("events", {})

    def day(event: dict) -> str:
        return datetime.fromtimestamp(event["date"] + offset, UTC).date().isoformat()

    splits = sorted(
        (day(s), Fraction(str(s["numerator"])) / Fraction(str(s["denominator"])))
        for s in events.get("splits", {}).values()
    )
    dividends = []
    for d in events.get("dividends", {}).values():
        amount = Decimal(str(d["amount"]))
        for when, ratio in splits:  # 拆股以前的分红，雅虎也按新股数折算了，这里乘回去
            if when > day(d):
                amount = amount * ratio.numerator / ratio.denominator
        dividends.append([day(d), str(amount)])
    return {
        "currency": result["meta"]["currency"],
        "dividends": sorted(dividends),
        "splits": [[when, r.numerator, r.denominator] for when, r in splits],
    }


def parse_fx(result: dict) -> list[list[str]]:
    """[日期, 1 美元合多少]，按日期排。"""
    close = result["indicators"]["quote"][0]["close"]
    days = [datetime.fromtimestamp(t, UTC).date().isoformat() for t in result["timestamp"]]
    return [[d, str(c)] for d, c in zip(days, close, strict=True) if c]


def yahoo(client: httpx.Client, _known: dict) -> dict:
    def chart(symbol: str) -> dict:
        params = {"period1": int(START.timestamp()), "period2": int(time.time()), "interval": "1d", "events": "div,split"}  # fmt: skip
        r = bn.fetch(client, f"{CHART}/{symbol}", params).raise_for_status()
        return r.json()["chart"]["result"][0]

    tickers = sorted({s.ticker for s in identity.load().values()})
    with ThreadPoolExecutor(5) as pool:  # 有一个取不到就整份作废，不留半份
        stocks = pool.map(lambda t: parse_stock(chart(yahoo_symbol(t))), tickers)
        rates = pool.map(lambda c: parse_fx(chart(f"{c}=X")), CURRENCIES)
        return {
            "stocks": dict(zip(tickers, stocks, strict=True)),
            "fx": dict(zip(CURRENCIES, rates, strict=True)),
        }


def binance(client: httpx.Client, known: dict) -> dict:
    """每只股票合约：上线时刻、结算记录查到哪一刻、分红结算 [时刻, 费率, 标记价]。下架了的留着上次的。"""
    now = int(time.time() * 1000)
    for s in bn.rest(client, f"{bn.REST}/exchangeInfo", {}).raise_for_status().json()["symbols"]:
        if s["contractType"] != "TRADIFI_PERPETUAL" or not s["underlyingType"].endswith("EQUITY"):
            continue
        rows = bn.pages(client, f"{bn.REST}/fundingRate", {"symbol": s["symbol"]}, lambda r: r["fundingTime"], s["onboardDate"], now)  # fmt: skip
        table = bn.settle_table(rows)
        known[s["symbol"]] = {
            "listed_ms": s["onboardDate"],
            "through_ms": rows[-1]["fundingTime"] if rows else s["onboardDate"],
            "special": table.filter(pl.col("special")).select("calc_time_ms", "rate", "mark").rows(),
        }  # fmt: skip
    return known


def hyperliquid(client: httpx.Client, known: dict) -> dict:
    """每个合约上线的那天，从第一根日线看。上线日不会变，问过的不再问。"""
    post, now = hl.http_post(client, pause_s=1.5), int(time.time() * 1000)
    for venue, coin in identity.load():
        if venue == "hyperliquid_xyz" and coin not in known:
            req = {"coin": coin, "interval": "1d", "startTime": 0, "endTime": now}
            known[coin] = post({"type": "candleSnapshot", "req": req})[0]["t"]
    return known


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--root", type=Path, required=True)
    p.add_argument("sources", nargs="+", choices=["yahoo", "binance", "hyperliquid"])
    args = p.parse_args(argv)
    folder = args.root / "corp"
    folder.mkdir(parents=True, exist_ok=True)
    with httpx.Client(timeout=30, headers={"User-Agent": "Mozilla/5.0"}) as client:
        for name in args.sources:
            path = folder / f"{name}.json"
            known = json.loads(path.read_text()) if path.exists() else {}
            got = {"yahoo": yahoo, "binance": binance, "hyperliquid": hyperliquid}[name](client, known)  # fmt: skip
            tmp = path.with_suffix(".part")
            tmp.write_text(json.dumps(got, indent=1) + "\n")
            tmp.rename(path)
            print(f"{path}：{len(got.get('stocks', got))} 只")


if __name__ == "__main__":
    main()

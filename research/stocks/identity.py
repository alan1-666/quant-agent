"""每只股票合约是哪只正股：标的编号、一张几股、在哪个市场上市。表在 config/stocks.csv。

    python -m research.stocks.identity [--out 文件]    # 补上两家新上架的，再核对整张表。有问题退出码 3

只看合约名会认错：GIGADEV 在币安是港股，在 Hyperliquid 是 A 股；币安的 BBX 是黑莓。两家的行情接口又都不给
标的编号，所以从写明取价来源的地方拿代码（币安的指数成分、Hyperliquid 股票区的规格页），到 OpenFIGI 换成编号。
"""

import argparse
import csv
import html
import re
import sys
import time
from pathlib import Path
from typing import NamedTuple

import httpx

from research.data import binance
from research.data import hyperliquid as hl
from research.data.books import call

CONFIG = Path(__file__).parents[2] / "config" / "stocks.csv"
FIGI = "https://api.openfigi.com/v3/mapping"
SPEC = "https://docs.trade.xyz/perpetuals/specifications-and-schedules/specification-index.md"
TOLERANCE = 0.05  # 两家的指数价最多差这么多。休市时各走各的，差过 2%；认错标的或股数，差得更多


class Stock(NamedTuple):
    figi: str  # 国家这一级的编号：美股在几个交易所挂牌都是一个，京东的美股和港股是两个
    units: str  # 一张合约是几股。空的不能和别的合约比：价格是港币数，却按 USDT 结算
    market: str  # 用币安接口的叫法，EQUITY 是美股
    ticker: str
    name: str


Table = dict[tuple[str, str], Stock]  # (场所, 合约) → 正股
Code = tuple[str, str, str]  # (交易所, 代码, 一张几股)。交易所用 OpenFIGI 的写法

MARKETS = {
    "US": "EQUITY", "KS": "KR_EQUITY", "HK": "HK_EQUITY", "CG": "CN_EQUITY",
    "TT": "TW_EQUITY", "JT": "JP_EQUITY", "IS": "IN_EQUITY",
}  # fmt: skip


def load(path: Path = CONFIG) -> Table:
    with path.open(encoding="utf-8", newline="") as f:
        return {(r.pop("venue"), r.pop("symbol")): Stock(**r) for r in csv.DictReader(f)}


def save(table: Table, path: Path) -> None:
    with path.open("w", encoding="utf-8", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(["venue", "symbol", *Stock._fields])
        w.writerows([*key, *stock] for key, stock in sorted(table.items()))


def pairs(table: Table) -> list[tuple[str, str]]:
    """能配成对的 (币安合约, Hyperliquid 合约)：标的编号和每张股数都相同。对不上的不在里面。"""
    side = {v: [(k[1], s) for k, s in table.items() if k[0] == v and s.units] for v in ("binance_um", "hyperliquid_xyz")}  # fmt: skip
    return [
        (a, b)
        for a, x in side["binance_um"]
        for b, y in side["hyperliquid_xyz"]
        if (x.figi, x.units) == (y.figi, y.units)
    ]


# ---- 从两家认出是哪只正股 ----

_SOURCES = [
    (r"FMV\.([A-Z.]+)", "US"),
    (r"KK_RFR_A(\d{6})KRW", "KS"),
    (r"KK_RFR_(\d+)HKD", "HK"),
    (r"(\d{6})CNY", "CG"),
]
_EXCHANGES = {
    "Nasdaq": "US", "NYSE": "US", "NYSE Arca": "US", "NYSE American": "US", "Cboe BZX": "US",
    "HKEX": "HK", "KRX": "KS", "TSE": "JT", "SSE": "CG", "SSE STAR": "CG", "NSE": "IS",
}  # fmt: skip


def from_binance(constituents: list[dict]) -> Code | None:
    """币安的指数成分，形如 KK_RFR_700HKD_USD//uindex(USDTUSD)。认不出返回 None。"""
    for c in constituents:
        source, _, converted = c["symbol"].partition("//")
        for pattern, exchange in _SOURCES:
            if m := re.match(pattern, source):
                # 后半截是换算成 USDT。没有的就是拿港币价直接当 USDT 价：HK0700 和 TENCENT 都是腾讯，差 7.8 倍
                return exchange, m[1].replace(".", "/"), "1" if converted else ""
    return None


def from_xyz(page: str) -> dict[str, Code | None]:
    """规格页的每一行，说明里写着「references 1 share of … (Nasdaq: TSLA)」。指数、商品、外汇是 None。"""
    out: dict[str, Code | None] = {}
    for coin, row in re.findall(r'<tr data-market-coin="([^"]+)">(.*?)</tr>', page, re.S):
        text = html.unescape(row)
        # 两倍做多闪迪的 ETF 会写两个代码，第一个才是它自己
        code = re.search(r"\(([A-Za-z ]+): ?([A-Z0-9./]+)\)", text)
        units = re.search(r"references (\d+) ", text)
        if not code:
            out[coin] = None
            continue
        exchange = _EXCHANGES.get(code[1], code[1])
        ticker = code[2].lstrip("0") if exchange == "HK" else code[2]
        out[coin] = exchange, ticker, units[1] if units else ""
    return out


def lookup(client: httpx.Client, codes: list[tuple[str, str]]) -> dict[tuple[str, str], tuple]:
    """(交易所, 代码) → (标的编号, 名字)。查不到或者不止一个的，不在结果里。"""
    out = {}
    for i in range(0, len(codes), 10):
        if i:
            time.sleep(2.5)  # 不用密钥的上限：一分钟 25 次，一次 10 个
        part = codes[i : i + 10]
        jobs = [{"idType": "TICKER", "idValue": t, "exchCode": e} for e, t in part]
        found = binance.fetch(client, FIGI, method="POST", json=jobs).raise_for_status().json()
        for code, answer in zip(part, found, strict=True):
            data = answer.get("data", [])
            if len(data) == 1:
                out[code] = data[0]["compositeFIGI"], data[0]["name"]
    return out


# ---- 补新的，核对旧的 ----


def refresh(table: Table, client: httpx.Client) -> list[str]:
    """两家在交易、表里还没有的补进 table，已有的不改。返回要人看的问题。"""

    def bn(path: str, **params) -> object:
        return call(client, f"{binance.REST}/{path}", params=params)

    listed = {
        s["symbol"]: s["underlyingType"]
        for s in bn("exchangeInfo")["symbols"]
        if s["contractType"] == "TRADIFI_PERPETUAL" and s["underlyingType"].endswith("EQUITY")
    }
    meta, ctxs = call(client, hl.URL, method="POST", json={"type": "metaAndAssetCtxs", "dex": "xyz"})  # fmt: skip
    oracle = {u["name"]: c["oraclePx"] for u, c in zip(meta["universe"], ctxs, strict=True) if not u.get("isDelisted")}  # fmt: skip
    spec = from_xyz(binance.fetch(client, SPEC).raise_for_status().text)

    new: dict[tuple[str, str], Code | None] = {}
    for symbol in listed:
        if ("binance_um", symbol) not in table:
            new["binance_um", symbol] = from_binance(bn("constituents", symbol=symbol)["constituents"])  # fmt: skip
    for name, code in spec.items():
        if code and name in oracle and ("hyperliquid_xyz", name) not in table:
            new["hyperliquid_xyz", name] = code

    problems = []
    known = lookup(client, sorted({c[:2] for c in new.values() if c}))
    for key, code in new.items():
        if code is None or code[:2] not in known or code[0] not in MARKETS:
            problems.append(f"{key[1]}：认不出是哪只正股（{code}），要手工补一行")
            continue
        figi, name = known[code[:2]]
        table[key] = Stock(figi, code[2], MARKETS[code[0]], f"{code[1]} {code[0]}", name)

    for symbol, market in listed.items():
        row = table.get(("binance_um", symbol))
        if row and row.market != market:
            problems.append(f"{symbol}：表里是 {row.market}，币安现在写的是 {market}")
    for name, code in spec.items():
        row = table.get(("hyperliquid_xyz", name))
        if row and code and row.ticker != f"{code[1]} {code[0]}":
            problems.append(f"{name}：表里是 {row.ticker}，规格页现在写的是 {code[1]} {code[0]}")
    index = {x["symbol"]: x["indexPrice"] for x in bn("premiumIndex")}
    for a, b in pairs(table):
        if a in listed and b in oracle and abs(float(index[a]) / float(oracle[b]) - 1) > TOLERANCE:
            problems.append(f"{a} 和 {b}：指数价 {index[a]} 和 {oracle[b]}，差得太多，不像同一只")
    # 私人公司的合约也不在规格页上，这里只提一句，不算问题
    print("规格页没写的：", sorted(set(oracle) - set(spec)))
    return problems


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--out", type=Path, default=CONFIG)
    args = p.parse_args(argv)
    table = load()
    old = set(table)
    with httpx.Client(timeout=20, follow_redirects=True) as client:
        problems = refresh(table, client)
    save(table, args.out)
    for key in sorted(set(table) - old):
        print("新增", *key, *table[key])
    print(f"一共 {len(table)} 只合约，两家能配成对的 {len(pairs(table))} 对")
    for line in problems:
        print(line)
    if problems:
        sys.exit(3)


if __name__ == "__main__":
    main()

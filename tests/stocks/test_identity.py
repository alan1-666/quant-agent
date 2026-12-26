import json
import re

import httpx
import pytest

from research.stocks import identity
from research.stocks.identity import Stock

TABLE = identity.load()
PAIRS = identity.pairs(TABLE)


def test_the_table_is_well_formed():
    assert list(TABLE) == sorted(TABLE)
    stocks: dict[str, tuple] = {}
    for (venue, symbol), s in TABLE.items():
        assert venue in ("binance_um", "hyperliquid_xyz"), symbol
        assert re.fullmatch(r"BBG[0-9A-Z]{9}", s.figi) and s.units in ("1", ""), symbol
        assert identity.MARKETS[s.ticker.split()[1]] == s.market, symbol
        assert stocks.setdefault(s.figi, s[2:]) == s[2:], symbol  # 同一个编号，别的几列也得一样


def test_look_alikes_are_not_paired():
    paired = {a for a, _ in PAIRS}
    assert "TENCENTUSDT" in paired
    # 港股对 A 股；价格是港币数的；京东在币安是港股，Hyperliquid 没有；SHEIN 也是港币数
    assert not paired & {"GIGADEVUSDT", "HK0700USDT", "JDUSDT", "HK0625USDT"}
    assert ("SAMSUNGUSDT", "xyz:SMSN") in PAIRS and ("BBXUSDT", "xyz:BB") in PAIRS


def test_the_same_stock_in_different_sizes_is_not_paired():
    one = Stock("BBG000N9MNX3", "1", "EQUITY", "TSLA US", "TESLA INC")
    for a, b, paired in (("1", "1", True), ("10", "1", False), ("", "", False)):
        table = {("binance_um", "A"): one._replace(units=a), ("hyperliquid_xyz", "B"): one._replace(units=b)}  # fmt: skip
        assert bool(identity.pairs(table)) == paired


def test_everything_registered_for_the_dividend_study_is_paired():
    # docs/research/events-01.md 里登记的五笔
    want = {("SAMSUNGUSDT", "xyz:SMSN"), *((f"{s}USDT", f"xyz:{s}") for s in ("DRAM", "LYTE", "ORCL", "ACN"))}  # fmt: skip
    assert want <= set(PAIRS)


@pytest.mark.parametrize(
    ("symbols", "code"),
    [
        (["TSLAUSDT", "TSLA:USLF24//uindex(USDTUSD)", "FMV.TSLA//uindex(USDTUSD)"], ("US", "TSLA", "1")),
        (["FMV.BRK.B//uindex(USDTUSD)"], ("US", "BRK/B", "1")),
        (["KK_RFR_A005930KRW_USD//uindex(USDTUSD)"], ("KS", "005930", "1")),
        (["KK_RFR_700HKD_USD//uindex(USDTUSD)", "0700HK//uindex(USDTHKD)"], ("HK", "700", "1")),
        (["KK_RFR_700HKD", "0700HK"], ("HK", "700", "")),  # 没换算：港币价直接当 USDT 价
        (["688825CNY//uindex(USDTCNH)"], ("CG", "688825", "1")),
        (["TSMC//uindex(USDTTWD)"], None),  # 台股只写名字，要手工填
    ],
)  # fmt: skip
def test_the_index_sources_say_which_stock(symbols, code):
    assert identity.from_binance([{"symbol": s} for s in symbols]) == code


def row(coin: str, text: str) -> str:
    return f'<tr data-market-coin="{coin}">\n<td>\n{text}\n</td></tr>\n'


PAGE = (
    row("xyz:SP500", "S&#38;P500 references the S&#38;P 500 Index")
    + row("xyz:SMSN", "SAMSUNG references 1 Samsung common share (KRX: 005930).")
    + row("xyz:TENCENT", "TENCENT references 1 ordinary share of Tencent (HKEX: 00700).")
    + row("xyz:SNXX", "references 1 share of the 2X ETF (Cboe BZX: SNXX) of SNDK (Nasdaq: SNDK)")
    + row("xyz:SHOP", "references 1 share of Shopify (TSX: SHOP)")
)


def test_the_spec_page_says_which_stock():
    assert identity.from_xyz(PAGE) == {
        "xyz:SP500": None,
        "xyz:SMSN": ("KS", "005930", "1"),
        "xyz:TENCENT": ("HK", "700", "1"),
        "xyz:SNXX": ("US", "SNXX", "1"),
        "xyz:SHOP": ("TSX", "SHOP", "1"),  # 不认识的交易所原样留着，后面会报出来
    }


SAMSUNG = Stock("BBG000BCY2S8", "1", "KR_EQUITY", "005930 KS", "SAMSUNG ELECTRONICS CO LTD")


class Web:
    """两家交易所、规格页和 OpenFIGI 的假接口。"""

    def __init__(self, tencent_index: str = "46", samsung_market: str = "KR_EQUITY"):
        self.price = {"SAMSUNGUSDT": "137.5", "TENCENTUSDT": tencent_index, "XAUUSDT": "4000"}
        self.kind = {"SAMSUNGUSDT": samsung_market, "TENCENTUSDT": "HK_EQUITY", "XAUUSDT": "COMMODITY"}  # fmt: skip
        self.asked: list[str] = []

    def __call__(self, request: httpx.Request) -> httpx.Response:
        path = request.url.path
        if path.endswith("exchangeInfo"):
            return httpx.Response(200, json={"symbols": [{"symbol": s, "contractType": "TRADIFI_PERPETUAL", "underlyingType": k} for s, k in self.kind.items()]})  # fmt: skip
        if path.endswith("premiumIndex"):
            return httpx.Response(200, json=[{"symbol": s, "indexPrice": p} for s, p in self.price.items()])  # fmt: skip
        if path.endswith("constituents"):
            self.asked.append(request.url.params["symbol"])
            return httpx.Response(200, json={"constituents": [{"symbol": "KK_RFR_700HKD_USD//uindex(USDTUSD)"}]})  # fmt: skip
        if path.endswith("mapping"):
            known = {"700": ("BBG000BJ35N5", "TENCENT HOLDINGS LTD")}
            jobs = json.loads(request.content)
            return httpx.Response(200, json=[{"data": [dict(zip(("compositeFIGI", "name"), known[j["idValue"]], strict=True))]} if j["idValue"] in known else {"warning": "No identifier found."} for j in jobs])  # fmt: skip
        if path.endswith("specification-index.md"):
            return httpx.Response(200, text=PAGE)
        names = {"xyz:SMSN": "135", "xyz:TENCENT": "45.9", "xyz:SHOP": "150", "xyz:OPENAI": "9"}
        return httpx.Response(200, json=[{"universe": [{"name": n} for n in names]}, [{"oraclePx": p} for p in names.values()]])  # fmt: skip


def refresh(web: Web) -> tuple[identity.Table, list[str]]:
    table = {("binance_um", "SAMSUNGUSDT"): SAMSUNG, ("hyperliquid_xyz", "xyz:SMSN"): SAMSUNG}
    with httpx.Client(transport=httpx.MockTransport(web)) as client:
        return table, identity.refresh(table, client)


def test_new_listings_are_added_and_unknown_ones_are_reported(tmp_path):
    web = Web()
    table, problems = refresh(web)
    tencent = Stock("BBG000BJ35N5", "1", "HK_EQUITY", "700 HK", "TENCENT HOLDINGS LTD")
    assert table["binance_um", "TENCENTUSDT"] == table["hyperliquid_xyz", "xyz:TENCENT"] == tencent
    assert identity.pairs(table) == [("SAMSUNGUSDT", "xyz:SMSN"), ("TENCENTUSDT", "xyz:TENCENT")]
    assert web.asked == ["TENCENTUSDT"]  # 已经登记的、不是股票的都不去问
    assert len(table) == 4
    (problem,) = problems
    assert "xyz:SHOP" in problem and "手工补" in problem
    identity.save(table, tmp_path / "t.csv")
    assert identity.load(tmp_path / "t.csv") == table


def test_a_price_that_does_not_fit_or_a_moved_market_is_reported():
    _, problems = refresh(Web(tencent_index="359", samsung_market="EQUITY"))
    assert any("TENCENTUSDT 和 xyz:TENCENT" in p and "不像同一只" in p for p in problems)
    assert any("SAMSUNGUSDT：表里是 KR_EQUITY，币安现在写的是 EQUITY" in p for p in problems)

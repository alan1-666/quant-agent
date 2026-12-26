"""取原料：假接口，不联网。"""

import json

import httpx
import pytest

from research.events import sources
from research.stocks.identity import Stock

DAY = 86_400


@pytest.mark.parametrize(
    ("ticker", "symbol"),
    [
        ("BRK/B US", "BRK-B"), ("700 HK", "0700.HK"), ("9988 HK", "9988.HK"), ("005930 KS", "005930.KS"),
        ("688256 CG", "688256.SS"), ("2330 TT", "2330.TW"), ("285A JT", "285A.T"),
    ],
)  # fmt: skip
def test_yahoo_symbol(ticker, symbol):
    assert sources.yahoo_symbol(ticker) == symbol


def test_dividends_before_a_split_are_scaled_back():
    """雅虎把拆股前的分红也按新股数折算了。拆股当天和以后的不用动。"""
    t = 1_790_000_000
    events = {
        "dividends": {str(d): {"date": t + d * DAY, "amount": a} for d, a in ((0, 0.1), (5, 0.1), (10, 0.3), (20, 0.4))},
        "splits": {"a": {"date": t + 5 * DAY, "numerator": 3.0, "denominator": 1.0}, "b": {"date": t + 20 * DAY, "numerator": 1.0, "denominator": 8.0}},
    }  # fmt: skip
    got = sources.parse_stock({"meta": {"currency": "USD", "gmtoffset": -4 * 3600}, "events": events})  # fmt: skip
    assert [a for _, a in got["dividends"]] == ["0.0375", "0.0125", "0.0375", "0.4"]
    assert [s[1:] for s in got["splits"]] == [[3, 1], [1, 8]]


def test_dates_are_local():
    seoul_open = 1_790_640_000  # 2026-09-29 09:00 首尔，UTC 是 09-29 00:00
    events = {"dividends": {"x": {"date": seoul_open - 3600, "amount": 4601.0}}}
    got = sources.parse_stock({"meta": {"currency": "KRW", "gmtoffset": 9 * 3600}, "events": events})  # fmt: skip
    assert got == {"currency": "KRW", "dividends": [["2026-09-29", "4601.0"]], "splits": []}
    assert sources.parse_stock({"meta": {"currency": "USD", "gmtoffset": 0}})["dividends"] == []


def test_split_ratios_that_are_not_whole():
    events = {"splits": {"x": {"date": 1_790_000_000, "numerator": 1.49, "denominator": 1.0}}}
    got = sources.parse_stock({"meta": {"currency": "CNY", "gmtoffset": 0}, "events": events})
    assert got["splits"] == [["2026-09-21", 149, 100]]


def test_days_without_a_rate_are_skipped():
    result = {"timestamp": [0, DAY, 2 * DAY], "indicators": {"quote": [{"close": [1400.5, None, 1401.0]}]}}  # fmt: skip
    assert sources.parse_fx(result) == [["1970-01-01", "1400.5"], ["1970-01-03", "1401.0"]]


def serve(handler) -> httpx.Client:
    return httpx.Client(transport=httpx.MockTransport(handler))


def test_binance_keeps_only_dividend_settlements(monkeypatch):
    monkeypatch.setattr("time.sleep", lambda s: None)

    def contract(symbol, kind="TRADIFI_PERPETUAL", underlying="EQUITY"):
        return {"symbol": symbol, "contractType": kind, "underlyingType": underlying, "onboardDate": 5}  # fmt: skip

    def handler(request):
        q = dict(request.url.params)
        if request.url.path.endswith("exchangeInfo"):
            return httpx.Response(200, json={"symbols": [contract("SPYUSDT"), contract("NEWUSDT"), contract("XAUUSDT", underlying="COMMODITY"), contract("BTCUSDT", kind="PERPETUAL")]})  # fmt: skip
        assert q["symbol"] in ("SPYUSDT", "NEWUSDT")
        rows = [
            {"fundingTime": 10, "fundingRate": "0.0001", "markPrice": "700"},
            {"fundingTime": 20, "fundingRate": "-0.0026", "markPrice": "746.20", "rateType": "Special"},
            {"fundingTime": 30, "fundingRate": "0.0001", "markPrice": "745", "rateType": "Regular"},
        ]  # fmt: skip
        return httpx.Response(200, json=[r for r in rows if r["fundingTime"] >= int(q["startTime"])] if q["symbol"] == "SPYUSDT" else [])  # fmt: skip

    old = {"GONEUSDT": {"listed_ms": 1, "through_ms": 2, "special": []}}
    with serve(handler) as client:
        got = sources.binance(client, dict(old))
    assert got == old | {
        "SPYUSDT": {"listed_ms": 5, "through_ms": 30, "special": [(20, "-0.0026", "746.20")]},
        "NEWUSDT": {"listed_ms": 5, "through_ms": 5, "special": []},  # 刚上线，还没结过
    }


def test_hyperliquid_asks_only_about_new_contracts(monkeypatch):
    monkeypatch.setattr("time.sleep", lambda s: None)
    table = {("hyperliquid_xyz", "xyz:SNDK"): None, ("hyperliquid_xyz", "xyz:NEW"): None, ("binance_um", "SPYUSDT"): None}  # fmt: skip
    monkeypatch.setattr(sources.identity, "load", lambda: table)
    asked = []

    def handler(request):
        asked.append(json.loads(request.content)["req"]["coin"])
        return httpx.Response(200, json=[{"t": 777}, {"t": 888}])

    with serve(handler) as client:
        assert sources.hyperliquid(client, {"xyz:SNDK": 5}) == {"xyz:SNDK": 5, "xyz:NEW": 777}
    assert asked == ["xyz:NEW"]


def test_a_failed_fetch_leaves_the_old_file_alone(tmp_path, monkeypatch):
    monkeypatch.setattr("time.sleep", lambda s: None)
    stocks = {("binance_um", s): Stock(s, "1", "EQUITY", f"{s} US", "") for s in ("GOOD", "BAD")}
    monkeypatch.setattr(sources.identity, "load", lambda: stocks)
    real, bad = httpx.Client, {"BAD": 404}

    def handler(request):
        name = request.url.path.rsplit("/", 1)[-1]
        chart = {"meta": {"currency": "USD", "gmtoffset": 0}, "timestamp": [0], "indicators": {"quote": [{"close": [2.5]}]}}  # fmt: skip
        return httpx.Response(bad.get(name, 200), json={"chart": {"result": [chart]}})

    monkeypatch.setattr(httpx, "Client", lambda **kw: real(transport=httpx.MockTransport(handler)))
    path = tmp_path / "corp" / "yahoo.json"
    path.parent.mkdir()
    path.write_text('{"stocks": {}}')
    with pytest.raises(httpx.HTTPStatusError):
        sources.main(["--root", str(tmp_path), "yahoo"])
    assert path.read_text() == '{"stocks": {}}'
    bad.clear()
    sources.main(["--root", str(tmp_path), "yahoo"])
    got = json.loads(path.read_text())
    assert (list(got["stocks"]), got["fx"]["KRW"]) == (["BAD US", "GOOD US"], [["1970-01-01", "2.5"]])  # fmt: skip

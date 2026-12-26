import hashlib
import io
import json
import zipfile

import httpx
import numpy as np
import polars as pl
import pytest

from research.data import binance as bn
from research.data.colfile import read_dataset


def zipped(text: str, name: str = "x.csv") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        z.writestr(name, text)
    return buf.getvalue()


HEADER = "open_time,open,high,low,close,volume,close_time,quote_volume,count,taker_buy_volume,taker_buy_quote_volume,ignore\n"
T0 = 1_577_836_800_000  # 2020-01-01 00:00 UTC


def kline(i: int, o="7189.43", h="7190.52", lo="7177", c="7182.44", v="246.092") -> str:
    t = T0 + i * 60_000
    return f"{t},{o},{h},{lo},{c},{v},{t + 59_999},1767430.16121,336,46.630,334813.19820,0\n"


# ---- 解析 ----


def test_parses_files_with_and_without_a_header():
    body = kline(0) + kline(1)
    old, new = bn.parse_klines(zipped(body)), bn.parse_klines(zipped(HEADER + body))
    assert old.equals(new)
    assert old["open_time_ms"].to_list() == [T0, T0 + 60_000]
    assert old["low"].to_list() == ["7177", "7177"]  # 原样保留成字符串
    assert old["trades"].to_list() == [336, 336]


def test_parses_funding():
    df = bn.parse_funding(
        zipped("calc_time,funding_interval_hours,last_funding_rate\n1790812800001,8,0.00007981\n")
    )
    assert df.row(0) == (1790812800001, 8, "0.00007981")


# ---- 十进制字符串 → 整数 ----


def test_to_fixed_is_exact_string_arithmetic():
    s = pl.Series("p", ["7189.43", "7177", "0.1", "83576.80", "12.3", "0", "100.00"])
    assert bn.to_fixed(s, 2).tolist() == [718943, 717700, 10, 8357680, 1230, 0, 10000]
    assert bn.to_fixed(pl.Series("r", ["0.00007981", "-0.00010000", "0.0001"]), 8).tolist() == [
        7981,
        -10000,
        10000,
    ]
    # 浮点做不到的例子：这个数乘 100 在浮点里是 114.99999999999999
    assert bn.to_fixed(pl.Series("p", ["1.15"]), 2).tolist() == [115]


def test_to_fixed_expands_scientific_notation_exactly():
    # 真实数据里出现过：币安 2020 年的资金费率文件里有 "8.4E-7"
    s = pl.Series("r", ["0.00010000", "8.4E-7", "-1.5e-5", "1E-8", "2.5E+1"])
    assert bn.to_fixed(s, 8).tolist() == [10000, 84, -1500, 1, 2_500_000_000]
    with pytest.raises(bn.DataError, match="超过 8 位"):
        bn.to_fixed(pl.Series("r", ["8.4E-9"]), 8)


def test_to_fixed_matches_decimal_on_random_values():
    from decimal import Decimal

    rng = np.random.default_rng(7)
    whole, frac = rng.integers(0, 10**9, 5000), rng.integers(0, 10**4, 5000)
    texts = [
        f"{w}.{f:04d}".rstrip("0").rstrip(".") if i % 3 else f"{w}.{f:04d}"
        for i, (w, f) in enumerate(zip(whole, frac, strict=True))
    ]
    got = bn.to_fixed(pl.Series("p", texts), 4)
    assert got.tolist() == [int(Decimal(t) * 10**4) for t in texts]


def test_to_fixed_refuses_to_lose_precision():
    with pytest.raises(bn.DataError, match="超过 2 位"):
        bn.to_fixed(pl.Series("p", ["1.00", "7189.431"]), 2)
    assert bn.to_fixed(pl.Series("p", ["7189.4300"]), 2).tolist() == [718943]  # 多出来的是 0，可以


# ---- 连续性 ----


def test_minutes_must_be_contiguous():
    ok = np.array([T0, T0 + 60_000, T0 + 120_000])
    bn.check_minutes(ok, "x")
    with pytest.raises(bn.DataError, match="缺了 2 分钟"):
        bn.check_minutes(np.array([T0, T0 + 180_000]), "x")
    with pytest.raises(bn.DataError, match="重复或乱序"):
        bn.check_minutes(np.array([T0, T0]), "x")
    with pytest.raises(bn.DataError, match="重复或乱序"):
        bn.check_minutes(np.array([T0 + 60_000, T0]), "x")
    with pytest.raises(bn.DataError, match="整分钟"):
        bn.check_minutes(np.array([T0 + 1]), "x")
    with pytest.raises(bn.DataError, match="没有数据"):
        bn.check_minutes(np.array([], dtype=np.int64), "x")


def test_funding_times_are_snapped_to_the_minute():
    got = bn.snap_funding_time(np.array([1790812800001, 1790841600005, 1790870399999]), "x")
    assert got.tolist() == [1790812800000, 1790841600000, 1790870400000]
    # 除息那一刻：普通结算和分红结算差 9 毫秒，或者差 1 秒。第二次加 1 毫秒分开
    for later in (1790812800009, 1790812801002):
        got = bn.snap_funding_time(np.array([1790812800001, later, 1790816400001]), "x")
        assert got.tolist() == [1790812800000, 1790812800001, 1790816400000]
    with pytest.raises(bn.DataError, match="超过 5 秒"):
        bn.snap_funding_time(np.array([1790812805001]), "x")
    for bad in ([1, 2, 3], [2, 1], [1, 1]):  # 一分钟三次、倒着来、完全重复
        with pytest.raises(bn.DataError, match="重复或乱序"):
            bn.snap_funding_time(1790812800000 + np.array(bad), "x")


def test_bars_with_impossible_prices_are_rejected():
    good = bn.parse_klines(zipped(kline(0)))
    bn.build_bars([good], 2, "x")
    bad = bn.parse_klines(zipped(kline(0, h="7180.00")))  # 最高价比开盘价还低
    with pytest.raises(bn.DataError, match="对不上"):
        bn.build_bars([bad], 2, "x")


# ---- 下载和校验 ----


def test_checksum_mismatch_is_an_error():
    content = b"abc"
    bn.verify(content, hashlib.sha256(content).hexdigest() + "  f.zip\n", "f.zip")
    with pytest.raises(bn.DataError, match="sha256"):
        bn.verify(b"abd", hashlib.sha256(content).hexdigest() + "  f.zip\n", "f.zip")


def test_download_verifies_then_keeps_the_file_and_skips_it_next_time(tmp_path):
    import httpx

    payload = zipped(kline(0))
    calls = []

    def handler(request: httpx.Request) -> httpx.Response:
        calls.append(str(request.url))
        if request.url.path.endswith(".CHECKSUM"):
            return httpx.Response(200, text=hashlib.sha256(payload).hexdigest() + "  x.zip\n")
        return httpx.Response(200, content=payload)

    client = httpx.Client(transport=httpx.MockTransport(handler))
    path = bn.download(client, tmp_path, "klines_1m", "BTCUSDT", "2020-01")
    assert path.read_bytes() == payload
    assert (
        calls[0]
        == "https://data.binance.vision/data/futures/um/monthly/klines/BTCUSDT/1m/BTCUSDT-1m-2020-01.zip"
    )
    bn.download(client, tmp_path, "klines_1m", "BTCUSDT", "2020-01")
    assert len(calls) == 2  # 第二次没有再请求

    bad = httpx.Client(
        transport=httpx.MockTransport(
            lambda r: (
                httpx.Response(200, text="00  x\n")
                if r.url.path.endswith("CHECKSUM")
                else httpx.Response(200, content=payload)
            )
        )
    )
    with pytest.raises(bn.DataError):
        bn.download(bad, tmp_path, "funding", "BTCUSDT", "2020-01")
    assert not list((tmp_path / "raw/binance_um/funding").rglob("*"))  # 校验不过的文件不落盘


def test_months_spans_year_boundaries():
    assert bn.months("2023-11", "2024-02") == ["2023-11", "2023-12", "2024-01", "2024-02"]
    assert bn.months("2024-05", "2024-05") == ["2024-05"]


# ---- 整条流程：原始文件 → 数据湖 → 列文件 ----


def write_marks(root, rows):
    path = root / "lake/binance_um/funding_mark/BTCUSDT.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    pl.DataFrame(rows, schema=["calc_time_ms", "rate", "mark"], orient="row").write_parquet(path)
    index = root / "lake/binance_um/index_1h/BTCUSDT.parquet"
    index.parent.mkdir(parents=True, exist_ok=True)
    pl.DataFrame({"open_time_ms": [T0], "open": ["1"]}).write_parquet(index)


def test_pipeline_from_zip_to_column_files(tmp_path):
    raw = tmp_path / "k.zip"
    raw.write_bytes(
        zipped(kline(0) + kline(1, o="7182.43", h="7182.44", lo="7178.75", c="7179.01", v="70.909"))
    )
    bn.to_lake(tmp_path, "klines_1m", "BTCUSDT", "2020-01", raw)
    raw.write_bytes(zipped("1577836800003,8,0.00010000\n1577865600000,8,-0.00002500\n"))
    bn.to_lake(tmp_path, "funding", "BTCUSDT", "2020-01", raw)
    write_marks(tmp_path, [
        (1577836800000, "0.0001", "7189.43500000"),  # 多几毫秒少几毫秒都是同一次；半分钱进位
        (1577865600004, "-0.00002500", "7190.12499999"),
        (1577894400000, "0.5", "1"),  # 范围外多出来的不影响
    ])  # fmt: skip

    assert bn.convert(tmp_path, "BTCUSDT", "2020-01", "2020-01", price_exp=2) == {
        "bars": 2,
        "funding": 2,
        "marks_from_index": 0,
    }
    bars = read_dataset(tmp_path / "col/binance_um/BTCUSDT/bars")
    assert list(bars) == ["open_time_ns", "open", "high", "low", "close", "volume"]
    assert bars["open_time_ns"].tolist() == [T0 * 1_000_000, (T0 + 60_000) * 1_000_000]
    assert bars["open"].tolist() == [718943, 718243]
    assert bars["low"].tolist() == [717700, 717875]
    assert bars["volume"].tolist() == [246.092, 70.909]
    funding = read_dataset(tmp_path / "col/binance_um/BTCUSDT/funding")
    assert funding["funding_time_ns"].tolist() == [T0 * 1_000_000, 1577865600000 * 1_000_000]
    assert funding["rate"].tolist() == [10000, -2500]
    assert funding["price"].tolist() == [718944, 719012]

    # 数据湖和列文件逐行对得上：列文件里的整数 ÷ 10^exp，就是湖里那一列的浮点值，一位不差
    lake = pl.read_parquet(bn.lake_path(tmp_path, "klines_1m", "BTCUSDT", "2020-01"))
    for name in ("open", "high", "low", "close"):
        assert (bars[name] / 100 == lake[f"{name}_f"].to_numpy()).all()
        assert lake[name].dtype == pl.String  # 湖里保留了原始的十进制字符串


def test_convert_fails_when_a_month_has_a_hole(tmp_path):
    raw = tmp_path / "k.zip"
    raw.write_bytes(zipped(kline(0) + kline(2)))
    bn.to_lake(tmp_path, "klines_1m", "BTCUSDT", "2020-01", raw)
    raw.write_bytes(zipped("1577836800003,8,0.0001\n"))
    bn.to_lake(tmp_path, "funding", "BTCUSDT", "2020-01", raw)
    with pytest.raises(bn.DataError, match="缺了 1 分钟"):
        bn.convert(tmp_path, "BTCUSDT", "2020-01", "2020-01", price_exp=2)


@pytest.mark.parametrize(
    ("marks", "why"),
    [
        ([(T0, "0.0001", "7189")], "没有标记价格"),
        ([(T0, "0.0001", "7189"), (T0 + 8 * bn.HOUR_MS, "0.0003", "7190")], "费率不一样"),
    ],
)
def test_funding_must_match_the_settlement_prices(marks, why):
    funding = pl.DataFrame({
        "calc_time_ms": [T0 + 3, T0 + 8 * bn.HOUR_MS], "interval_hours": [8, 8], "rate": ["0.0001", "0.0002"],
    })  # fmt: skip
    df = pl.DataFrame(marks, schema=["calc_time_ms", "rate", "mark"], orient="row")
    with pytest.raises(bn.DataError, match=why):
        bn.build_funding([funding], df, 2, "x")


def test_a_dividend_settlement_next_to_a_regular_one():
    """数字是 SPYUSDT 2026-09-18 除息那次的，接口原样返回的。"""
    rows = [
        {"fundingTime": 1789686000001, "fundingRate": "0.00000000", "markPrice": "762.76232462", "rateType": "Regular"},
        {"fundingTime": 1789689600001, "fundingRate": "0.00000000", "markPrice": "763.02477117", "rateType": "Regular"},
        {"fundingTime": 1789689601002, "fundingRate": "-0.00252289", "markPrice": "763.01398045", "rateType": "Special"},
    ]  # fmt: skip
    file = pl.DataFrame({"calc_time_ms": [r["fundingTime"] for r in rows], "rate": [r["fundingRate"] for r in rows]})  # fmt: skip
    got = bn.build_funding([file], bn.settle_table(rows), 2, "x")
    hour = 1789686000000 * 1_000_000
    assert got["funding_time_ns"].tolist() == [hour, hour + 3600 * 10**9, hour + 3600 * 10**9]
    assert got["rate"].tolist() == [0, 0, -252289] and got["price"].tolist() == [
        76276,
        76302,
        76301,
    ]
    assert got["special"].tolist() == [0, 0, 1]
    # 这一段里没有分红，列也要在：分几段转的，拼起来各段的列得一样
    assert bn.build_funding([file[:2]], bn.settle_table(rows), 2, "x")["special"].tolist() == [0, 0]
    # 从来没有过分红的，不多这一列
    assert "special" not in bn.build_funding([file[:2]], bn.settle_table(rows[:2]), 2, "x")

    same = [r | {"rateType": "Regular"} for r in rows]
    with pytest.raises(bn.DataError, match="同一分钟结算了两次"):
        bn.build_funding([file], bn.settle_table(same), 2, "x")
    with pytest.raises(bn.DataError, match="不认识的结算类型：Adjusted"):
        bn.settle_table([rows[0] | {"rateType": "Adjusted"}])


def test_settlements_without_a_mark_price_use_the_index():
    marks = pl.DataFrame(
        {"calc_time_ms": [T0 + 3, T0 + 8 * bn.HOUR_MS], "rate": ["0.1", "0.1"], "mark": ["", "5.5"]}
    )
    index = pl.DataFrame({"open_time_ms": [T0, T0 + 8 * bn.HOUR_MS], "open": ["7.1", "9"]})
    got, n = bn.fill_marks(marks, index, "x")
    assert got["mark"].to_list() == ["7.1", "5.5"] and n == 1  # 有标记价格的不动
    with pytest.raises(bn.DataError, match="也没有指数价格"):
        bn.fill_marks(marks, index[1:], "x")


def test_settle_prices_page_to_the_end_of_the_range(tmp_path):
    hours = 31 * 24
    end = T0 + hours * bn.HOUR_MS  # 2020-02-01 00:00，这一刻的结算也要
    calls = []

    def serve(request):
        q = request.url.params
        calls.append(request.url.path)
        step = 8 * bn.HOUR_MS if "fundingRate" in request.url.path else bn.HOUR_MS // 2
        ts = [t for t in range(T0, end + 9 * bn.HOUR_MS, step) if int(q["startTime"]) <= t <= int(q["endTime"])]  # fmt: skip
        ts = ts[: int(q["limit"])]
        if "fundingRate" in request.url.path:
            return httpx.Response(200, json=[{"fundingTime": t, "fundingRate": "0.1", "markPrice": "5"} for t in ts])  # fmt: skip
        return httpx.Response(200, json=[[t, "7", "8", "6", "7"] for t in ts])

    with httpx.Client(transport=httpx.MockTransport(serve)) as client:
        rows = bn.fetch_settle_prices(client, tmp_path, "BTCUSDT", "2020-01", "2020-01")
    assert rows == {"funding_mark": 31 * 3 + 1, "index_1h": 2 * hours + 1}
    assert len(calls) == 3  # 指数价格翻了一页
    index = pl.read_parquet(tmp_path / "lake/binance_um/index_1h/BTCUSDT.parquet")
    assert index["open_time_ms"].is_unique().all() and index["open_time_ms"][-1] == end


# ---- refdata ----

INFO = {
    "symbols": [
        {
            "symbol": "BTCUSDT",
            "pricePrecision": 2,
            "quantityPrecision": 3,
            "filters": [
                {
                    "filterType": "PRICE_FILTER",
                    "tickSize": "0.10",
                    "minPrice": "261.10",
                    "maxPrice": "809484",
                },
                {
                    "filterType": "LOT_SIZE",
                    "stepSize": "0.001",
                    "minQty": "0.001",
                    "maxQty": "1000",
                },
                {"filterType": "MIN_NOTIONAL", "notional": "100"},
            ],
        }
    ]
}


def test_refdata_takes_precision_from_the_exchange_and_keeps_numbers_as_strings():
    doc = bn.refdata_from_exchange_info(INFO, {"BTCUSDT": 1}, "0.0002", "0.0005", "0.0002")
    assert doc == {
        "instruments": [
            {
                "id": 1, "venue": "binance_um", "kind": "perp", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3,
                "tick": "0.10", "lot": "0.001", "min_notional": "100",
                "maker_fee": "0.0002", "taker_fee": "0.0005", "slippage": "0.0002",
            }
        ]
    }  # fmt: skip
    json.dumps(doc)


def test_refdata_rejects_unknown_symbols_and_unrepresentable_precision():
    with pytest.raises(bn.DataError, match="没有 ETHUSDT"):
        bn.refdata_from_exchange_info(INFO, {"ETHUSDT": 2}, "0", "0", "0")
    info = json.loads(json.dumps(INFO))
    info["symbols"][0]["pricePrecision"] = 6
    with pytest.raises(bn.DataError, match="超过 8"):
        bn.refdata_from_exchange_info(info, {"BTCUSDT": 1}, "0", "0", "0")
    info["symbols"][0]["pricePrecision"] = 0
    with pytest.raises(bn.DataError, match="超过了声明的精度"):
        bn.refdata_from_exchange_info(info, {"BTCUSDT": 1}, "0", "0", "0")


def test_refdata_says_which_stock_a_contract_is():
    info = json.loads(json.dumps(INFO))
    contract = info["symbols"][0] | {"symbol": "JDUSDT", "underlyingType": "HK_EQUITY"}
    info["symbols"].append(contract)
    crypto, jd = bn.refdata_from_exchange_info(info, {"BTCUSDT": 1, "JDUSDT": 2}, "0", "0", "0")["instruments"]  # fmt: skip
    assert "figi" not in crypto
    assert (jd["figi"], jd["units"], jd["market"]) == ("BBG006GX54X6", "1", "HK_EQUITY")
    contract["symbol"] = "NEWUSDT"  # 刚上架，对照表里还没有
    with pytest.raises(bn.DataError, match="stocks.csv 里没有"):
        bn.refdata_from_exchange_info(info, {"NEWUSDT": 3}, "0", "0", "0")


def test_saving_one_venue_keeps_the_others(tmp_path):
    a = {"id": 1, "venue": "binance_um", "symbol": "BTCUSDT"}
    b = {"id": 3, "venue": "uniswap_v3_arb", "symbol": "WETHUSDC_500"}
    bn.save_refdata(tmp_path, [b])
    bn.save_refdata(tmp_path, [a])
    bn.save_refdata(tmp_path, [{**b, "tick": "0.1"}])
    doc = json.loads((tmp_path / "refdata.json").read_text())
    assert doc == {"instruments": [a, {**b, "tick": "0.1"}]}

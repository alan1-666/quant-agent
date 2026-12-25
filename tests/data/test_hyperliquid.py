import json
from decimal import Decimal

import polars as pl
import pytest

from research.data import binance as bn
from research.data import hyperliquid as hl
from research.data.colfile import read_dataset

T0 = 1_797_724_800_000  # 2026-12-20 00:00 UTC，整天的起点
M = hl.MINUTE_MS


def candle(i: int, close="100.5", n=3) -> dict:
    t = T0 + i * M
    return {
        "t": t,
        "T": t + M - 1,
        "s": "BTC",
        "i": "1m",
        "o": "100",
        "c": close,
        "h": "101",
        "l": "99.5",
        "v": "1.25",
        "n": n,
    }


def fake_post(
    candles: dict[str, list[dict]],
    funding: list[dict] | None = None,
    calls: list | None = None,
    volume: str = "1.0",
):
    def post(body: dict):
        if calls is not None:
            calls.append(body)
        if body["type"] == "metaAndAssetCtxs":
            universe = [{"name": "OLD", "isDelisted": True}] + [{"name": c} for c in candles]
            return [{"universe": universe}, [{"dayNtlVlm": volume}] * len(universe)]
        if body["type"] == "candleSnapshot":
            rows = candles[body["req"]["coin"]]
            if isinstance(rows, Exception):
                raise rows
            return rows
        if body["type"] == "fundingHistory":
            return [r for r in (funding or []) if r["time"] >= body["startTime"]][:500]
        raise AssertionError(body)

    return post


def test_parse_keeps_strings_and_drops_the_unclosed_candle():
    now = T0 + 2 * M + 30_000  # 第 2 根还没收盘
    df = hl.parse_klines([candle(0), candle(1), candle(2)], now)
    assert df["open_time_ms"].to_list() == [T0, T0 + M]
    assert df["low"].to_list() == ["99.5", "99.5"]  # 原样保留成字符串
    assert df.schema == hl.KLINE_SCHEMA
    assert hl.parse_klines([], now).schema == hl.KLINE_SCHEMA


def test_gaps():
    assert hl.gaps([T0, T0 + M, T0 + 2 * M]) == []
    assert hl.gaps([T0, T0 + M, T0 + 5 * M, T0 + 6 * M]) == [(T0 + 2 * M, 3)]
    assert hl.gaps([]) == []


def test_record_splits_by_utc_day_and_reruns_add_nothing(tmp_path):
    rows = [candle(i) for i in range(-3, 4)]  # 跨过 UTC 零点：前一天 3 根，当天 4 根
    now = T0 + 4 * M
    state = hl.record(tmp_path, fake_post({"BTC": rows}), now)
    assert state["coins"] == ["BTC"] and state["added"] == 7 and state["failed"] == {}  # 下架的不录
    files = sorted(p.name for p in (tmp_path / "klines_1m" / "BTC").iterdir())
    assert files == ["2026-12-19.parquet", "2026-12-20.parquet"]
    assert len(pl.read_parquet(tmp_path / "klines_1m" / "BTC" / "2026-12-19.parquet")) == 3

    # 窗口往后挪：重叠的不重复，新的接上；同一分钟以新拉到的为准
    rows2 = [candle(3, close="777")] + [candle(i) for i in range(4, 6)]
    state = hl.record(tmp_path, fake_post({"BTC": rows2}), T0 + 6 * M)
    assert state["added"] == 2
    day = pl.read_parquet(tmp_path / "klines_1m" / "BTC" / "2026-12-20.parquet")
    assert day["open_time_ms"].to_list() == [T0 + i * M for i in range(6)]
    assert day["close"][3] == "777"
    assert hl.check(tmp_path, T0 + 6 * M) == []


def test_a_third_party_dex_is_recorded_on_its_own(tmp_path, monkeypatch):
    """股票区：请求带上 dex，存到自己的目录，不碰默认的那份。"""
    calls = []
    fake = fake_post({"xyz:TSLA": [candle(0), candle(1)]}, calls=calls)
    monkeypatch.setattr(hl, "http_post", lambda client: fake)
    monkeypatch.setattr(hl.time, "time", lambda: (T0 + 2 * M) / 1000)
    hl.main(["record", "--dex", "xyz", "--root", str(tmp_path)])
    assert calls[0] == {"type": "metaAndAssetCtxs", "dex": "xyz"}
    assert {c.get("coin") or c["req"]["coin"] for c in calls[1:]} == {"xyz:TSLA"}
    assert hl.load_times(tmp_path / "lake/hyperliquid_xyz", "xyz:TSLA") == [T0, T0 + M]
    assert [p.name for p in (tmp_path / "lake").iterdir()] == ["hyperliquid_xyz"]
    with pytest.raises(SystemExit):  # 回测数据那两条命令还不认它，不能悄悄用默认市场的
        hl.main(["convert", "--dex", "xyz", "--root", str(tmp_path), "--to", "2026-12"])


def test_a_market_nobody_traded_is_not_a_problem(tmp_path):
    """冷门股票周末没人交易，K 线停着是正常的；有成交额却没有新 K 线才是问题。"""
    now = T0 + 30 * 60 * M
    candles = {"xyz:MELI": [candle(0), candle(1)], "xyz:NEW": []}
    hl.record(tmp_path, fake_post(candles, volume="0.0"), now)
    assert hl.check(tmp_path, now) == []
    hl.record(tmp_path, fake_post(candles, volume="75.0"), now)
    assert hl.check(tmp_path, now) == [
        "xyz:MELI：最后一根比录制时间早 29 小时",
        "xyz:NEW：没有数据",
    ]


def test_funding_pages_and_resumes_from_the_last_row(tmp_path):
    hour = 3_600_000
    now = T0 + 700 * hour
    rows = [
        {
            "coin": "BTC",
            "fundingRate": f"0.0000{i:04d}",
            "premium": "0.0001",
            "time": now - (700 - i) * hour,
        }
        for i in range(700)
    ]
    calls = []
    hl.WINDOW_MS, saved = 800 * hour, hl.WINDOW_MS  # 让 700 条都落在第一次的范围里，走到第二页
    try:
        hl.record(tmp_path, fake_post({"BTC": [candle(0)]}, rows, calls), now)
    finally:
        hl.WINDOW_MS = saved
    df = pl.read_parquet(tmp_path / "funding" / "BTC.parquet")
    assert len(df) == 700 and df["rate"][0] == "0.00000000" and df["time_ms"].is_sorted()
    assert sum(c["type"] == "fundingHistory" for c in calls) == 2

    calls.clear()
    more = rows + [{"coin": "BTC", "fundingRate": "0.5", "premium": "0", "time": now}]
    hl.record(tmp_path, fake_post({"BTC": [candle(0)]}, more, calls), now + 1)
    df = pl.read_parquet(tmp_path / "funding" / "BTC.parquet")
    assert len(df) == 701 and df["rate"][-1] == "0.5"
    (f,) = [c for c in calls if c["type"] == "fundingHistory"]
    assert f["startTime"] == rows[-1]["time"] + 1


def test_backfill_takes_coins_and_then_needs_no_config(tmp_path, monkeypatch):
    """录制的那台机器上只部署了代码，没有 config 目录。"""
    rows = [{"time": T0 + h * 3_600_000, "fundingRate": "0.1", "premium": "0"} for h in range(3)]
    fake = fake_post({}, rows)
    meta = {"universe": [{"name": "BTC", "szDecimals": 5}]}
    monkeypatch.setattr(hl, "http_post", lambda client, pause_s: lambda body: meta if body["type"] == "meta" else fake(body))  # fmt: skip
    monkeypatch.chdir(tmp_path)
    hl.main(["backfill", "--root", str(tmp_path), "--coins", "BTC", "--from", "2026-12"])
    assert len(pl.read_parquet(tmp_path / "lake/hyperliquid/funding/BTC.parquet")) == 3


def test_check_reports_every_kind_of_problem(tmp_path):
    assert hl.check(tmp_path, T0) == ["还没有录制过"]

    holey = [candle(0), candle(1), candle(5)]
    now = T0 + 6 * M
    hl.record(tmp_path, fake_post({"BTC": holey, "ETH": RuntimeError("超时"), "SOL": []}), now)
    problems = hl.check(tmp_path, now)
    assert any(p.startswith("BTC：从 2026-12-20 00:02（UTC）起缺 3 根") for p in problems)
    assert any(p.startswith("ETH：上次录制失败") and "超时" in p for p in problems)
    assert "SOL：没有数据" in problems
    assert len(problems) == 3
    assert json.loads((tmp_path / "state.json").read_text())["failed"].keys() == {"ETH"}

    # 录制停了：超过 26 小时没有新的一次
    late = hl.check(tmp_path, now + 27 * 3_600_000)
    assert late[0] == "上次录制是 27 小时前"


def test_check_flags_a_coin_whose_candles_stopped(tmp_path):
    now = T0 + 25 * 3_600_000
    hl.record(tmp_path, fake_post({"BTC": [candle(0), candle(1)]}), now)
    assert hl.check(tmp_path, now) == ["BTC：最后一根比录制时间早 24 小时"]


# ---- 回测数据 ----

H = 3_600_000


@pytest.mark.parametrize(
    ("price", "sz", "tick"),
    [
        ("1234.5", 1, "0.1"),  # 官方例子：1234.5 可以，1234.56 不行
        ("0.001234", 0, "0.000001"),  # 官方例子：最多 6 位小数
        ("0.01234", 1, "0.00001"),  # 官方例子：szDecimals = 1 时最多 5 位
        ("123456", 5, "1"),  # 官方例子：整数总是可以，12345.6 不行
        ("12345", 5, "1"),
        ("45298", 5, "1"),  # 12-22 实际盘口：BTC 的价差是 1
        ("1472.1", 4, "0.1"),  # ETH 的价差是 0.1
        ("999.99", 4, "0.01"),
    ],
)
def test_tick_size_follows_the_official_rule(price, sz, tick):
    assert hl.tick_size(Decimal(price), sz) == Decimal(tick)


def funding(rows):
    return pl.DataFrame(
        {"time_ms": [r[0] for r in rows], "rate": [r[1] for r in rows], "premium": "0"},
        schema=hl.FUNDING_SCHEMA,
    )


def index(hours):
    return pl.DataFrame({"open_time_ms": [T0 + h * H for h in hours], "open": [f"4500{h}.05" for h in hours]})  # fmt: skip


def test_funding_keeps_late_settlements_late_and_rounds_the_rate():
    ns = 1_000_000
    df = funding([
        (T0 - H, "0.1"),  # K 线之前的，不要
        (T0 + 13, "0.0000197950"),  # 整点后几毫秒 → 整点；第 9 位是 5，进位
        (T0 + H + 887_645, "-0.0006133368"),  # 晚了 14 分 47 秒 → 01:14，不能提前到整点
        (T0 + 3 * H, "0.0000125"),  # 漏了一次，允许
    ])  # fmt: skip
    out = hl.funding_columns(df, index(range(5)), 1, T0 * ns, (T0 + 3 * H) * ns, "x")
    assert out["funding_time_ns"].tolist() == [T0 * ns, (T0 + H + 14 * M) * ns, (T0 + 3 * H) * ns]
    assert out["rate"].tolist() == [1980, -61334, 1250]
    assert out["price"].tolist() == [
        450001,
        450011,
        450031,
    ]  # 所在整点的指数价格；晚到的也用那个整点
    with pytest.raises(bn.DataError, match="指数价格"):
        hl.funding_columns(df, index([0, 3]), 1, T0 * ns, (T0 + 3 * H) * ns, "x")


@pytest.mark.parametrize("hours", [[0, 1, 4], [3, 4], [0, 1]])  # 中间断、开头缺、末尾缺
def test_missing_funding_is_an_error(hours):
    df = funding([(T0 + h * H, "0.0000125") for h in hours])
    with pytest.raises(bn.DataError):
        hl.funding_columns(df, index(range(5)), 1, T0 * 10**6, (T0 + 4 * H) * 10**6, "x")


def test_convert_uses_binance_prices_and_says_so(tmp_path):
    n = 120
    bars = pl.DataFrame({
        "open_time_ms": [T0 + i * M for i in range(n)], "open": ["45000.49"] * n, "high": ["45010.5"] * n,
        "low": ["44999.40"] * n, "close": ["45000.51"] * n, "volume": ["1.5"] * n,
    })  # fmt: skip
    path = bn.lake_path(tmp_path, "klines_1m", "BTCUSDT", "2026-12")
    path.parent.mkdir(parents=True)
    bars.write_parquet(path)
    lake = tmp_path / "lake/hyperliquid"
    (lake / "funding").mkdir(parents=True)
    (lake / "meta.json").write_text(json.dumps({"BTC": 5}))
    funding([(T0 + h * H + 7, "0.0000125") for h in range(3)]).write_parquet(
        lake / "funding/BTC.parquet"
    )
    path = tmp_path / "lake/binance_um/index_1h/BTCUSDT.parquet"
    path.parent.mkdir(parents=True)
    index(range(4)).write_parquet(path)
    assert hl.convert(tmp_path, {"BTC": 4}, "2026-12", "2026-12") == {
        "BTC": {"bars": n, "funding": 3}
    }
    got = read_dataset(tmp_path / "col/hyperliquid/BTC/bars")
    # 1 位小数的整数，四舍五入到 1 美元的最小变动
    assert [int(got[k][0]) for k in ("open", "high", "low", "close")] == [
        450_000, 450_110, 449_990, 450_010,
    ]  # fmt: skip
    (entry,) = json.loads((tmp_path / "refdata.json").read_text())["instruments"]
    assert (entry["tick"], entry["lot"], entry["price_exp"], entry["qty_exp"]) == (
        "1", "0.00001", 1, 5,
    )  # fmt: skip
    assert entry["price_from"] == "binance_um/BTCUSDT"

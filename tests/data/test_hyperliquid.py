import json

import polars as pl

from research.data import hyperliquid as hl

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
    candles: dict[str, list[dict]], funding: list[dict] | None = None, calls: list | None = None
):
    def post(body: dict):
        if calls is not None:
            calls.append(body)
        if body["type"] == "meta":
            return {
                "universe": [{"name": c} for c in candles] + [{"name": "OLD", "isDelisted": True}]
            }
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

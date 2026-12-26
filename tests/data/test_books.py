"""盘口快照：假接口，不联网。"""

import json
import time

import httpx
import polars as pl
import pytest

from research.data import binance, books

DAY = 86_400_000
T0 = 20_000 * DAY  # 某天零点（UTC）


class Exchange:
    """两家的假接口。status 里写了的品种返回那个状态码。"""

    def __init__(self, **status):
        self.status, self.asked = status, []

    def client(self) -> httpx.Client:
        return httpx.Client(transport=httpx.MockTransport(self))

    def book(self, name: str) -> int:
        self.asked.append(name)
        return self.status.get(name, 200)

    def __call__(self, request: httpx.Request) -> httpx.Response:
        if request.url.path == "/fapi/v1/exchangeInfo":
            kinds = {
                "BTCUSDT": ("PERPETUAL", "TRADING"),
                "OLDUSDT": ("TRADIFI_PERPETUAL", "SETTLING"),
            }
            names = ["BTCUSDT", "OLDUSDT", "TSLAUSDT", "SAMSUNGUSDT", "DRAMUSDT"]
            rows = [(n, *kinds.get(n, ("TRADIFI_PERPETUAL", "TRADING"))) for n in names]
            return httpx.Response(200, json={"symbols": [{"symbol": n, "contractType": k, "status": s} for n, k, s in rows]})  # fmt: skip
        if request.url.path == "/fapi/v1/tradingSchedule":
            self.asked.append("时段")
            sessions = [{"startTime": 1, "endTime": 2, "type": "REGULAR"}]
            return httpx.Response(self.status.get("schedule", 200), json={"marketSchedules": {"EQUITY": {"sessions": sessions}}})  # fmt: skip
        if request.url.path == "/fapi/v1/depth":
            q = dict(request.url.params)
            assert q["limit"] == "50"
            return httpx.Response(self.book(q["symbol"]), json={"E": 7, "T": 5, "bids": [["137.90000", "15.16"], ["137.89000", "3"]], "asks": [["137.91000", "33.80"]]})  # fmt: skip
        body = json.loads(request.content)
        if body["type"] == "metaAndAssetCtxs":
            assert body["dex"] == "xyz"
            universe = [{"name": "xyz:SMSN"}, {"name": "xyz:GONE", "isDelisted": True}, {"name": "xyz:MELI"}]  # fmt: skip
            ctxs = [{"impactPxs": ["135.42", "135.458"], "oraclePx": "135.46"}, {"impactPxs": None, "oraclePx": "1"}, {"impactPxs": None, "oraclePx": "1622.0"}]  # fmt: skip
            return httpx.Response(200, json=[{"universe": universe}, ctxs])
        thin = body["coin"] == "xyz:MELI"
        side = [{"px": "135.44", "sz": "14.767", "n": 1}, {"px": "135.42", "sz": "78.72", "n": 4}]
        return httpx.Response(self.book(body["coin"]), json={"time": 9, "levels": [side, [] if thin else side]})  # fmt: skip


def read(lake, venue, day="2024-10-04"):
    return pl.read_parquet(lake / "books" / venue / f"{day}.parquet")


def test_both_venues_keep_the_text_and_all_levels(tmp_path):
    before = int(time.time() * 1000)
    assert books.record(tmp_path, Exchange().client(), T0) == []
    df = read(tmp_path, "binance_um")
    assert df["symbol"].to_list() == [
        "DRAMUSDT",
        "SAMSUNGUSDT",
        "TSLAUSDT",
    ]  # 加密的、在结算的都不录
    row = df.row(1, named=True)
    assert before <= row["time_ms"] <= int(time.time() * 1000)  # 收到的时刻，不是交易所标的
    assert row["venue_ms"] == 5 and row["impact_bid"] is None
    assert row["bid_px"] == ["137.90000", "137.89000"] and row["bid_sz"] == ["15.16", "3"]
    assert (row["ask_px"], row["ask_sz"]) == (["137.91000"], ["33.80"])
    meli, smsn = read(tmp_path, "hyperliquid_xyz").rows(named=True)
    assert (smsn["impact_bid"], smsn["impact_ask"], smsn["oracle"]) == (
        "135.42",
        "135.458",
        "135.46",
    )
    assert smsn["bid_sz"] == ["14.767", "78.72"] and smsn["venue_ms"] == 9
    assert meli["ask_px"] == [] and meli["impact_ask"] is None  # 一边没有挂单，照实存


def test_rounds_pile_up_in_one_file_a_day(tmp_path):
    for at in (T0, T0 + 600_000, T0 + DAY):
        books.record(tmp_path, Exchange().client(), at)
    assert read(tmp_path, "binance_um")["symbol"].to_list() == [s for s in ("DRAMUSDT", "SAMSUNGUSDT", "TSLAUSDT") for _ in range(2)]  # fmt: skip
    assert len(read(tmp_path, "hyperliquid_xyz", "2024-10-05")) == 2
    assert json.loads((tmp_path / "books/state.json").read_text()) == {
        "run_ms": T0 + DAY,
        "problems": [],
    }


def test_one_bad_symbol_does_not_cost_the_others(tmp_path):
    (problem,) = books.record(tmp_path, Exchange(TSLAUSDT=400).client(), T0)
    assert problem.startswith("binance_um TSLAUSDT：") and "400" in problem
    assert read(tmp_path, "binance_um")["symbol"].to_list() == ["DRAMUSDT", "SAMSUNGUSDT"]
    assert len(read(tmp_path, "hyperliquid_xyz")) == 2


@pytest.mark.parametrize("code", [429, 418, 403])  # 403 是币安的防火墙，接着要会封 IP
def test_a_rate_limit_stops_that_venue_at_once_and_keeps_what_it_has(tmp_path, code):
    fake = Exchange(SAMSUNGUSDT=code)
    (problem,) = books.record(tmp_path, fake.client(), T0)
    assert "停在第 1 个" in problem and f"fapi.binance.com 返回 {code}" in problem
    assert fake.asked == ["xyz:SMSN", "xyz:MELI", "TSLAUSDT", "SAMSUNGUSDT"]  # 没有再往下要
    assert read(tmp_path, "binance_um")["symbol"].to_list() == ["TSLAUSDT"]


def test_a_slow_venue_is_cut_off(tmp_path, monkeypatch):
    monkeypatch.setattr(books, "LIMIT_S", -1)
    problems = books.record(tmp_path, Exchange().client(), T0)
    assert ["只取到 0/" in p for p in problems] == [True, True]


def test_a_venue_that_is_down_is_reported_and_exits_3(tmp_path, monkeypatch, capsys):
    def reply(request):
        return httpx.Response(451) if "binance" in request.url.host else Exchange()(request)

    real = httpx.Client
    monkeypatch.setattr(books.httpx, "Client", lambda **kw: real(transport=httpx.MockTransport(reply)))  # fmt: skip
    monkeypatch.setattr(binance.time, "sleep", lambda s: None)
    with pytest.raises(SystemExit) as e:
        books.main(["--root", str(tmp_path)])
    assert e.value.code == 3 and "binance_um 停在第 0 个" in capsys.readouterr().out
    assert len(list((tmp_path / "lake/books/hyperliquid_xyz").glob("*.parquet"))) == 1


def test_the_trading_hours_are_saved_once_a_day(tmp_path):
    fake = Exchange()
    for at in (T0, T0 + 600_000, T0 + DAY):
        assert books.record(tmp_path, fake.client(), at) == []
    assert fake.asked.count("时段") == 2
    assert sorted(p.name for p in (tmp_path / "schedule").iterdir()) == ["2024-10-04.json", "2024-10-05.json"]  # fmt: skip
    saved = json.loads((tmp_path / "schedule/2024-10-04.json").read_text())
    assert saved["marketSchedules"]["EQUITY"]["sessions"][0]["type"] == "REGULAR"


def test_trading_hours_wait_for_a_clean_round_and_never_cost_the_books(tmp_path):
    limited = Exchange(TSLAUSDT=429)
    books.record(tmp_path, limited.client(), T0)
    assert "时段" not in limited.asked  # 刚被限频，不能再发请求
    (problem,) = books.record(tmp_path, Exchange(schedule=404).client(), T0)
    assert problem.startswith("交易时段：") and not (tmp_path / "schedule").exists()
    assert len(read(tmp_path, "binance_um")) == 3
    assert json.loads((tmp_path / "books/state.json").read_text())["problems"] == [problem]
    assert books.record(tmp_path, Exchange().client(), T0 + 600_000) == []
    assert (tmp_path / "schedule/2024-10-04.json").exists()

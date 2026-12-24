"""Hyperliquid 的同期回测数据：自己录的分钟线和资金费按天转成列文件，一直走到门 5。行情是造的，不联网。"""

import json
import shutil
from datetime import UTC, date, datetime, timedelta

import httpx
import numpy as np
import polars as pl
import pytest

from research.align import fetch, load
from research.data import hyperliquid as hl
from research.data.binance import DataError
from research.data.colfile import read_dataset, write_dataset
from research.gates import paper as gate
from research.mcp_server.server import REPO, Config
from research.registry import build, store
from tests.align.test_cli import BACKTEST, SEED, ship

BTC = {"id": 1, "venue": "hyperliquid", "kind": "perp", "symbol": "BTC", "price_exp": 1, "qty_exp": 5, "tick": "1", "lot": "0.00001",
       "min_notional": "10", "maker_fee": "0.00015", "taker_fee": "0.00045", "slippage": "0.0002", "price_from": "binance_um/BTCUSDT"}  # fmt: skip
FIRST, FULL, LAST = (
    date(2025, 12, 25),
    date(2025, 12, 29),
    date(2026, 1, 14),
)  # 取数的起点、录满的第一天、结尾
N = ((LAST - FIRST).days + 1) * 1440
M, H = 60_000, 3_600_000


def ms(day: date) -> int:
    return load.day_range(day)[0] // 10**6


T0, RECORDED = ms(FIRST), ms(FULL) - 6 * H  # 录制从 12-28 18:00 开始，第一天只有半天
CLOSE = 45_000 + np.cumsum(np.random.default_rng(1).integers(-15, 16, N))
OPEN = np.concatenate([[45_000], CLOSE[:-1]])
RATES = {T0 + h * H: f"0.0000{1000 + h}" for h in range(N // 60 + 1)}  # 含最后那个零点


def candle(i: int) -> dict:
    t, o, c = T0 + i * M, int(OPEN[i]), int(CLOSE[i])
    return {"t": t, "T": t + M - 1, "o": f"{o}.0", "h": f"{max(o, c) + 5}.0", "l": f"{min(o, c) - 5}.0", "c": f"{c}.0", "v": "1.25", "n": 3}  # fmt: skip


@pytest.fixture
def root(tmp_path):
    """研究机上录好的样子：分钟线从 12-28 18:00 起，资金费补过历史。"""

    def post(body):
        if body["type"] == "candleSnapshot":
            return [candle(i) for i in range((RECORDED - T0) // M, N)]
        return [{"time": t + 7, "fundingRate": r, "premium": "0"} for t, r in RATES.items() if t + 7 >= body["startTime"]][:500]  # fmt: skip

    lake = tmp_path / "lake/hyperliquid"
    now = T0 + N * M + 20 * M
    assert hl.record(lake, post, now, ["BTC"])["failed"] == {}
    hl._record_funding(lake, "BTC", post, now, T0)
    (tmp_path / "refdata.json").write_text(json.dumps({"instruments": [BTC]}))
    return tmp_path


def binance(asked: list, premium: float = 45.37) -> httpx.Client:
    """假的币安：同一时刻比 Hyperliquid 贵 45.37 美元，也就是 10 个基点：错用它的价格，门 5 过不了。"""

    def reply(request):
        q = request.url.params
        assert (request.url.path, q["symbol"], q["interval"]) == (
            "/fapi/v1/klines",
            "BTCUSDT",
            "1m",
        )
        first, last = -(-int(q["startTime"]) // M) * M, int(q["endTime"])
        rows = [candle((t - T0) // M) for t in range(first, last + 1, M)][: int(q["limit"])]
        asked.extend(r["t"] for r in rows)
        return httpx.Response(200, json=[[r["t"], *(f"{float(r[k]) + premium:.2f}" for k in "ohlc"), "10.000", r["T"]] for r in rows])  # fmt: skip

    return httpx.Client(transport=httpx.MockTransport(reply))


@pytest.fixture(autouse=True)
def no_waiting(monkeypatch):
    monkeypatch.setattr("research.data.binance.REST_GAP_S", 0)


def test_recorded_days_become_columns_and_only_the_warmup_is_borrowed(root):
    asked = []
    with binance(asked) as client:
        got = fetch.fetch(client, root, BTC, FIRST, LAST)
    # 录到的第一天只有半天，整天用币安的；之后一根都不借
    assert got == {"bars": N, "funding": N // 60 + 1, "borrowed_bars": 4 * 1440, "recorded_from": "2025-12-29"}  # fmt: skip
    assert (min(asked), max(asked)) == (T0, ms(FULL) - M)

    bars, funding = (read_dataset(root / "align/col/hyperliquid/BTC" / k) for k in ("bars", "funding"))  # fmt: skip
    assert np.array_equal(bars["open_time_ns"], (T0 + np.arange(N) * M) * 10**6)
    k = 4 * 1440
    assert np.array_equal(bars["close"][k:], CLOSE[k:] * 10) and set(bars["volume"][k:]) == {1.25}
    assert np.array_equal(
        bars["close"][:k], (CLOSE[:k] + 45) * 10
    )  # 取整到 Hyperliquid 的最小变动，1 美元
    # 结算价格是那个整点的开盘价；最后一个零点没有下一根线，用收盘价
    assert funding["funding_time_ns"].tolist() == [t * 10**6 for t in RATES]
    assert np.array_equal(funding["rate"], 1000 + np.arange(N // 60 + 1))
    assert np.array_equal(funding["price"][4 * 24 : -1], OPEN[k::60] * 10)
    assert (funding["price"][0], funding["price"][-1]) == (450_454, CLOSE[-1] * 10)

    # 从哪天起是自己录的，写在列文件旁边，比成交的时候要看。没写的那份，整份都是借的
    refdata = root / "refdata.json"
    assert load.instruments(refdata)[1]["recorded_from_ns"] == ms(FULL) * 10**6
    assert "recorded_from_ns" not in load.instruments(refdata, root / "col")[1]


def test_a_fetch_that_died_halfway_does_not_vouch_for_the_new_columns(root, monkeypatch):
    def full_disk(*_):
        raise OSError("磁盘满了")

    with binance([]) as client:
        fetch.fetch(client, root, BTC, FIRST, LAST)
        monkeypatch.setattr(fetch, "write_dataset", full_disk)
        with pytest.raises(OSError):
            fetch.fetch(client, root, BTC, FIRST, LAST)
    assert "recorded_from_ns" not in load.instruments(root / "refdata.json")[1]


def test_everything_that_was_not_recorded_is_listed(root):
    folder = root / "lake/hyperliquid/klines_1m/BTC"
    (folder / "2026-01-03.parquet").unlink()
    holey = pl.read_parquet(folder / "2026-01-05.parquet")
    pl.concat([holey[:600], holey[603:]]).write_parquet(folder / "2026-01-05.parquet")
    with binance([]) as client:
        with pytest.raises(
            DataError, match="2026-01-03 整天没有；2026-01-05 从 10:00 起缺 3 分钟$"
        ):
            fetch.fetch(client, root, BTC, FIRST, LAST)
        # 缺的不在要的范围里，不碍事
        assert fetch.fetch(client, root, BTC, date(2026, 1, 6), LAST)["borrowed_bars"] == 0
        # 整段都在录制之前：那就全是币安的价格，不是同期回测
        with pytest.raises(DataError, match="2025-12-29 才录满第一天"):
            fetch.fetch(client, root, BTC, FIRST, date(2025, 12, 28))
        with pytest.raises(DataError, match="ETH.*没有录制的分钟线"):
            fetch.fetch(client, root, BTC | {"symbol": "ETH"}, FIRST, LAST)


def test_funding_must_cover_the_borrowed_days_too(root):
    path = root / "lake/hyperliquid/funding/BTC.parquet"
    pl.read_parquet(path).filter(pl.col("time_ms") >= RECORDED).write_parquet(path)
    with binance([]) as client, pytest.raises(DataError, match="开头缺资金费，先跑 backfill"):
        fetch.fetch(client, root, BTC, FIRST, LAST)
    assert not (root / "align").exists()


def test_a_pool_has_nothing_to_fetch(root):
    with binance([]) as client, pytest.raises(load.AlignError, match="research.chain.bars"):
        fetch.fetch(client, root, BTC | {"venue": "uniswap_v3_arb"}, FIRST, LAST)


@pytest.mark.skipif(
    not BACKTEST.exists() or not SEED.exists(), reason="需要编好的回测程序和种子策略"
)
def test_a_hyperliquid_strategy_passes_the_paper_gate_on_recorded_days_only(root, conn, tmp_path):
    """种子策略预热 7 天，2026-01-01 进模拟盘，跑满 14 天。模拟盘是另一次回测：全程看 Hyperliquid 自己的行情，成交晚 300 毫秒。"""
    truth = tmp_path / "truth/hyperliquid/BTC"
    top, bottom = np.maximum(OPEN, CLOSE) + 5, np.minimum(OPEN, CLOSE) - 5
    write_dataset(truth / "bars", {"open_time_ns": (T0 + np.arange(N) * M) * 10**6, "open": OPEN * 10, "high": top * 10,
                                   "low": bottom * 10, "close": CLOSE * 10, "volume": np.full(N, 1.25)})  # fmt: skip
    write_dataset(truth / "funding", {"funding_time_ns": np.array(list(RATES)) * 10**6, "rate": 1000 + np.arange(len(RATES)),
                                      "price": np.append(OPEN[::60], CLOSE[-1]) * 10})  # fmt: skip
    cfg = Config(database_url="", lockbox_start=date(2027, 1, 1), data_dir=tmp_path / "truth", refdata=root / "refdata.json")  # fmt: skip
    capital, params = 10_000 * 10**8, {"from": "2020-01-01", "to": "2026-01-15", "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive"}  # fmt: skip
    code, stderr = cfg.run_backtest(cfg, SEED, params, tmp_path / "paper")
    assert code in (0, 3), stderr
    book, _ = load.backtest_book(tmp_path / "paper")

    cid = store.submit(conn, "fn a() {}", build=lambda _: build.Result(wasm=SEED.read_bytes()))["id"]  # fmt: skip
    store.set_stage(conn, cid, "DEDUP", who="gates", why="过了 4 道门")
    sid = store.start_paper(conn, cid, account_id=101, capital=capital, leverage_bp=10_000, instruments=[1])  # fmt: skip
    entered = datetime(2026, 1, 1, tzinfo=UTC)
    conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (entered,))
    empty = {k: v[:0] for k, v in book.equity.items()}
    ship(conn, load.Book(book.fills | {"ts_ns": book.fills["ts_ns"] + 300_000_000}, empty), account=101, strategy=sid)  # fmt: skip
    keep = book.equity["ts_ns"] >= int(entered.timestamp()) * 10**9
    rows = [(101, t, "paper", sid, e) for t, e in zip(*(book.equity[k][keep].tolist() for k in ("ts_ns", "equity")), strict=True)]  # fmt: skip
    with conn.cursor() as cur:
        cur.executemany("insert into live_equity values (%s,%s,%s,%s,%s,0,0)", rows)

    now = int((entered + timedelta(14, 5 * 3600)).timestamp()) * 10**9
    with binance([]) as client:
        fetch.fetch(client, root, BTC, FIRST, LAST)
    cfg.data_dir = root / "align/col"
    got = gate.run_paper_gate(cfg, conn, cid, gate.aligned, now)
    assert got["passed"], got["detail"]["failures"]
    assert got["detail"]["paper_fills"] > 20
    assert REPO not in cfg.data_dir.parents  # 用的是造的行情，不是本机那份

    # 同一份行情，但没有「从哪天起是自己录的」这个标记：查的必须是回测读的那个目录，不是默认的那个
    cfg.data_dir = tmp_path / "unmarked"
    shutil.copytree(root / "align/col", cfg.data_dir, ignore=shutil.ignore_patterns("recorded_from"))  # fmt: skip
    with pytest.raises(load.AlignError, match="整份借自"):
        gate.run_paper_gate(cfg, conn, cid, gate.aligned, now)
    cfg.data_dir = root / "align/col"

    # 录制要是 1 月 12 日傍晚才开始，比的 14 天里有 12 天是币安的价格。只差 3 个基点，五个指标都在阈值以内，
    # 所以不能靠它们拦，一开始就不给比
    for f in (root / "lake/hyperliquid/klines_1m/BTC").glob("*.parquet"):
        if f.stem < "2026-01-13":
            f.unlink()
    with binance([], premium=13) as client:
        assert fetch.fetch(client, root, BTC, FIRST, LAST)["recorded_from"] == "2026-01-13"
    with pytest.raises(load.AlignError, match="2026-01-13 起才是自己录的.*从 2026-01-01 开始.*最早 2026-01-27"):  # fmt: skip
        gate.run_paper_gate(cfg, conn, cid, gate.aligned, now)

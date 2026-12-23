"""命令行和读取：数据湖、库、重放和回测的输出目录。最后一段用真的回测程序走一遍，没编就跳过。"""

import json
import os
import subprocess
import sys
import types
import uuid
from datetime import date

import numpy as np
import polars as pl
import psycopg
import pytest

import research.data
from research.align import __main__ as cli
from research.align import load
from research.data.colfile import read_dataset, write_dataset
from research.mcp_server.server import REPO
from tests.align.test_compare import END, LIVE, MIN, RULES, START, book, record

DAY = date(2026, 1, 1)
BTC = {"id": 1, "venue": "binance_um", "kind": "perp", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3, "tick": "0.10", "lot": "0.001",
       "min_notional": "50", "maker_fee": "0.0002", "taker_fee": "0.0005", "slippage": "0.0002"}  # fmt: skip


@pytest.fixture
def files(monkeypatch):
    """记录文件的读取是另一个模块的事，这里换成按路径查表。"""
    table = {}
    stub = types.ModuleType("research.data.recfile")
    stub.read = lambda path: table[str(path)]
    monkeypatch.setitem(sys.modules, "research.data.recfile", stub)
    monkeypatch.setattr(research.data, "recfile", stub, raising=False)
    return table


@pytest.fixture
def root(tmp_path):
    (tmp_path / "refdata.json").write_text(json.dumps({"instruments": [BTC]}))
    return tmp_path


def lake_text(start, n):
    """数据湖里存的是十进制字符串，时间是毫秒。"""
    return pl.DataFrame({
        "open_time_ms": [start // 1_000_000 + i * 60_000 for i in range(n)],
        "open": ["50000.1"] * n, "high": ["50001"] * n, "low": ["49999.99"] * n, "close": ["50000.10"] * n, "volume": ["12.345"] * n,
    })  # fmt: skip


def run(capsys, *argv):
    code = cli.main([str(a) for a in argv])
    out = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    return code, out


def test_bars_from_a_monthly_lake_file(root, files, capsys):
    folder = root / "lake/binance_um/klines_1m/BTCUSDT"
    folder.mkdir(parents=True)
    # 月文件里还有第二天的
    lake_text(START, 2880).write_parquet(folder / "2026-01.parquet")
    lake = load.lake_bars(root, BTC, DAY)
    assert len(lake["open"]) == 1440
    assert [int(lake[k][0]) for k in ("open_time_ns", "open", "high", "low", "close", "volume")] == [START, 5_000_010, 5_000_100, 4_999_999, 5_000_010, 12_345]  # fmt: skip

    good = record(lake)
    files["h1"], files["h2"] = {"Kline": good[:700]}, {"Kline": good[700:], "Bbo": None}
    argv = ("bars", "--day", DAY, "--root", root, "--instrument", 1)
    code, out = run(capsys, *argv, "h1", "h2")
    assert code == 0 and [x["ok"] for x in out] == [True]

    bad = good.copy()
    bad["high"][61] += 1
    files["bad"] = {"Kline": bad}
    code, out = run(capsys, *argv, "bad")
    assert code == 1 and len(out) == 2 and not out[1]["ok"]
    assert (out[0]["utc"], out[0]["field"]) == ("2026-01-01 01:01:00", "high")

    # 没法比的几种，退出码和「不一致」分开
    files["empty"] = {}
    assert run(capsys, *argv, "empty")[0] == 2
    assert run(capsys, "bars", "--day", "2026-02-01", "--root", root, "--instrument", 1, "h1")[0] == 2  # fmt: skip
    assert run(capsys, "bars", "--day", DAY, "--root", root, "--instrument", 9, "h1")[0] == 2


def test_hyperliquid_lake_files_are_daily(root):
    folder = root / "lake/hyperliquid/klines_1m/BTC"
    folder.mkdir(parents=True)
    lake_text(START, 1440).write_parquet(folder / "2026-01-01.parquet")
    info = BTC | {"venue": "hyperliquid", "symbol": "BTC"}
    assert len(load.lake_bars(root, info, DAY)["open"]) == 1440


def test_a_strategy_that_stayed_silent_all_day(tmp_path, files, capsys):
    calls = {k: np.array(v, "<i8") for k, v in {"ts_ns": [START + MIN], "boot": [1], "warmup": [0], "n_targets": [0]}.items()}  # fmt: skip
    write_dataset(tmp_path / "calls", calls)
    write_dataset(tmp_path / "targets", {"ts_ns": np.zeros(0, "<i8"), "instrument_id": np.zeros(0, "<i8"), "weight": np.zeros(0)})  # fmt: skip
    (tmp_path / "replay.json").write_text('{"strategy_id": 3}')
    files["core"] = {}
    assert run(capsys, "targets", "--replay", tmp_path, "core")[0] == 0


# ---- 库 ----


@pytest.fixture
def db(monkeypatch):
    if "QUANT_DATABASE_URL" not in os.environ:
        pytest.skip("需要 Postgres：设置 QUANT_DATABASE_URL")
    url, schema = os.environ["QUANT_DATABASE_URL"], f"test_{uuid.uuid4().hex[:12]}"
    with psycopg.connect(url, autocommit=True) as conn:
        conn.execute(f"create schema {schema}")
        conn.execute(f"set search_path to {schema}")
        conn.execute((REPO / "research/live/schema.sql").read_text())
        monkeypatch.setenv("QUANT_DATABASE_URL", f"{url}?options=-csearch_path%3D{schema}")
        yield conn
        conn.execute(f"drop schema {schema} cascade")


def ship(conn, live, *, account=7, strategy=3, mode="paper", boot=1):
    f, e = live.fills, live.equity
    for i in range(len(f["ts_ns"])):
        conn.execute(
            "insert into live_fill values (%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s)",
            (account, i, boot, mode, strategy, int(f["instrument_id"][i]), int(f["ts_ns"][i]), 2**63 + i, int(f["side"][i]), True,
             int(f["price"][i]), int(f["qty"][i]), int(f["fee"][i])),
        )  # fmt: skip
    for t, v in zip(e["ts_ns"].tolist(), e["equity"].tolist(), strict=True):
        conn.execute("insert into live_equity values (%s,%s,%s,%s,%s,0,0)", (account, t, mode, strategy, v))  # fmt: skip


def test_live_book_reads_only_its_own_account_strategy_and_mode(db):
    want = book(LIVE, (10_000, 10_050))
    ship(db, want)
    ship(db, book(LIVE[:1], (1, 1)), account=8)
    ship(db, book(LIVE[:1], (1, 1)), account=9, mode="live")
    with cli.store.connect() as conn:
        got = load.live_book(conn, 7, 3)
        assert len(load.live_book(conn, 7, 4).fills["ts_ns"]) == 0
        assert len(load.live_book(conn, 9, 3).fills["ts_ns"]) == 0
    for a, b in ((got.fills, want.fills), (got.equity, want.equity)):
        assert a.keys() == b.keys() and all(np.array_equal(a[k], b[k]) for k in a)


# ---- 真的回测程序 ----

BACKTEST = REPO / "build/release/apps/backtest/backtest"
SEED = REPO / "target/wasm32-unknown-unknown/release/strategy_module.wasm"


@pytest.fixture(scope="module")
def world(tmp_path_factory):
    if not BACKTEST.exists() or not SEED.exists():
        pytest.skip("需要编好的回测程序和种子策略")
    root = tmp_path_factory.mktemp("align")
    (root / "refdata.json").write_text(json.dumps({"instruments": [BTC]}))
    n = 9 * 1440  # 种子策略先攒 7 天，第 8、9 天交易；要比的是第 9 天，也就是 2026-01-01
    steps = np.random.default_rng(1).integers(-1000, 1001, n)
    close = (500_000 + np.cumsum(steps)) * 10  # tick 0.10
    open_ = np.concatenate([[5_000_000], close[:-1]])
    t = START - 8 * 1440 * MIN + np.arange(n, dtype="<i8") * MIN
    folder = root / "col/binance_um/BTCUSDT"
    write_dataset(folder / "bars", {"open_time_ns": t, "open": open_, "high": np.maximum(open_, close) + 500,
                                    "low": np.minimum(open_, close) - 500, "close": close, "volume": np.ones(n)})  # fmt: skip
    write_dataset(folder / "funding", {k: np.array([v], "<i8") for k, v in {"funding_time_ns": START, "rate": 10_000, "price": 5_000_000}.items()})  # fmt: skip
    return root


def backtest(*argv):
    subprocess.run([BACKTEST, "--strategy", SEED, *argv], check=True, capture_output=True)


def test_replay_against_a_core_log(world, tmp_path, files, capsys):
    data = ("--data", world / "col", "--refdata", world / "refdata.json")
    backtest(*data, "--out", tmp_path / "bt", "--input-log", tmp_path / "in.log")
    backtest("--replay", tmp_path / "in.log", "--out", tmp_path / "re")
    _, targets, strategy = load.replayed(tmp_path / "re")
    # core 会记下每次输出，不只是变化的那些
    core = np.zeros(len(targets["ts_ns"]), load.TARGET_WEIGHT)
    core["bar_close_ns"], core["instrument_id"], core["weight"] = targets["ts_ns"], targets["instrument_id"], targets["weight"]  # fmt: skip
    core["n"] = 1
    assert strategy == 0 and len(core) > 40
    files["core"] = {"TargetWeight": core}
    code, out = run(capsys, "targets", "--replay", tmp_path / "re", "core")
    assert code == 0 and out[-1]["summary"]["replay_outputs"] == len(core)

    core["weight"][20] = np.nextafter(core["weight"][20], 2)
    code, out = run(capsys, "targets", "--replay", tmp_path / "re", "core")
    assert code == 1 and [x["kind"] for x in out[:-1]] == ["weight"]
    assert out[0]["bar_close_ns"] == targets["ts_ns"][20]


def test_a_backtest_against_itself_and_against_doubled_fees(world, tmp_path, db, capsys):
    data = ("--data", world / "col", "--refdata", world / "refdata.json")
    backtest(*data, "--out", tmp_path / "a")
    backtest(*data, "--out", tmp_path / "b", "--fee-mult", "2")
    (tmp_path / "research.json").write_text(json.dumps({"align": RULES | {"max_fee_bp": 0.01}}))
    same, capital = load.backtest_book(tmp_path / "a")
    assert capital == 10_000 * 10**8
    ship(db, trimmed(same))
    argv = ("fills", "--day", DAY, "--root", world, "--account", 7, "--strategy", 3, "--config", tmp_path / "research.json")  # fmt: skip
    code, out = run(capsys, *argv, "--backtest", tmp_path / "a")
    assert code == 0 and len(out) == 1
    s = out[0]["summary"]
    assert s["live_fills"] == s["backtest_fills"] > 5
    assert [s[k] for k in ("unmatched", "price_bp", "position_gap", "fee_bp", "return_bp")] == [0] * 5  # fmt: skip

    # 只有手续费不同：手续费差正好是这一天付的那么多，收益差是同一个数
    code, out = run(capsys, *argv, "--backtest", tmp_path / "b")
    fills = read_dataset(tmp_path / "a" / "fills")
    paid = int(fills["fee"][(fills["ts_ns"] > START) & (fills["ts_ns"] <= END)].sum())
    s = out[-1]["summary"]
    assert (s["price_bp"], s["position_gap"]) == (0, 0)
    assert s["fee_bp"] == pytest.approx(-paid / capital * 1e4)
    assert s["return_bp"] == pytest.approx(paid / capital * 1e4)
    assert code == 1 and "fee_bp" in [b["metric"] for b in out[-1]["breaches"]]


def trimmed(side):
    """权益每分钟一条，入库太慢；比对只用到窗口两端。"""
    keep = np.isin(side.equity["ts_ns"], [START, END])
    return load.Book(side.fills, {k: v[keep] for k, v in side.equity.items()})

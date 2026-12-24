"""命令行和读取：数据湖、库、重放和回测的输出目录。最后一段用真的回测程序走一遍，没编就跳过。"""

import json
import subprocess
import sys
import types
from datetime import UTC, date, datetime

import httpx
import numpy as np
import polars as pl
import pytest

import research.data
from research.align import __main__ as cli
from research.align import compare, fetch, load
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
    files["empty"], files["none"] = {}, {"Kline": good[:0]}
    assert run(capsys, *argv, "empty")[0] == 2
    assert run(capsys, *argv, "none")[0] == 2
    assert run(capsys, "bars", "--day", "2026-02-01", "--root", root, "--instrument", 1, "h1")[0] == 2  # fmt: skip
    assert run(capsys, "bars", "--day", DAY, "--root", root, "--instrument", 9, "h1")[0] == 2


class Exchange:
    """假的币安接口：1 分钟线和资金费，按 startTime、endTime、limit 给。"""

    def __init__(self, missing=()):
        self.calls, self.missing = [], missing

    def __call__(self, request):
        q = request.url.params
        self.calls.append(request.url.path)
        start, end, limit = (int(q[k]) for k in ("startTime", "endTime", "limit"))
        assert q["symbol"] == "BTCUSDT"
        if request.url.path == "/fapi/v1/fundingRate":
            times = [t for t in range(START // 10**6, start + 90 * 86_400_000, 8 * 3_600_000) if start <= t + 3 <= end]  # fmt: skip
            return httpx.Response(200, json=[{"fundingTime": t + 3, "fundingRate": "0.00010000", "markPrice": "50000.12345678"} for t in times][:limit])  # fmt: skip
        assert (request.url.path, q["interval"]) == ("/fapi/v1/klines", "1m")
        first = -(-start // 60_000) * 60_000  # 翻页时 startTime 不在整分钟上
        times = [t for t in range(first, end + 1, 60_000) if t not in self.missing][:limit]
        return httpx.Response(200, json=[[t, "50000.10", "50001.00", "49999.99", "50000.10", "12.345", t + 59_999, "1", 1, "1", "1", "0"] for t in times])  # fmt: skip

    def client(self):
        return httpx.Client(transport=httpx.MockTransport(self))


def test_the_current_month_is_fetched_by_day(root, files, capsys):
    argv = ("bars", "--day", "2026-01-02", "--root", root, "--instrument", 1, "h")
    assert run(capsys, *argv)[0] == 2  # 月度文件还没出，也没按天取过

    api = Exchange()
    with api.client() as client:
        assert fetch.fetch(client, root, BTC, DAY, date(2026, 1, 2)) == {"bars": 2880, "funding": 7}
        assert api.calls.count("/fapi/v1/klines") == 4  # 一天两页
        fetch.fetch(client, root, BTC, DAY, date(2026, 1, 2))
        assert api.calls.count("/fapi/v1/klines") == 4  # 取过的不再取
    lake = load.lake_bars(root, BTC, date(2026, 1, 2))
    assert [int(lake[k][0]) for k in ("open_time_ns", "open", "volume")] == [END, 5_000_010, 12_345]
    files["h"] = {"Kline": record(lake)}
    assert run(capsys, *argv)[0] == 0

    # 回测用的那份：两天连着，资金费从头一个零点到最后一个零点
    bars, funding = (read_dataset(root / "align/col/binance_um/BTCUSDT" / k) for k in ("bars", "funding"))  # fmt: skip
    assert (bars["open_time_ns"][0], bars["open_time_ns"][-1]) == (START, END + 1439 * MIN)
    assert funding["funding_time_ns"].tolist() == [START + i * 480 * MIN for i in range(7)]
    assert (funding["rate"][0], funding["price"][0]) == (10_000, 5_000_012)

    # 官方月度文件出来以后用官方的
    folder = root / "lake/binance_um/klines_1m/BTCUSDT"
    folder.mkdir(parents=True)
    lake_text(START, 2880).with_columns(open=pl.lit("1")).write_parquet(folder / "2026-01.parquet")
    assert load.lake_bars(root, BTC, DAY)["open"][0] == 100


def test_a_coin_is_only_fetched_while_it_is_on_the_list(root):
    """离开、回来、当天下架，切法和研究用的那份一样；整段都不在的不取，也不留旧的。"""
    hour, noon = 60 * MIN, START + 720 * MIN
    folder = root / "align/col/binance_um/BTCUSDT"

    def got(*members):
        with Exchange().client() as client:
            return fetch.fetch(client, root, BTC | {"members": members}, DAY, date(2026, 1, 4))

    back = START + 3 * 1440 * MIN  # 1 月 4 日回来，之后一直在
    assert got([0, END], [back, None]) == {"bars": 2880, "funding": 8}
    bars, funding = (read_dataset(folder / k) for k in ("bars", "funding"))
    want = np.r_[START + np.arange(1440) * MIN, back + np.arange(1440) * MIN]
    assert np.array_equal(bars["open_time_ns"], want)
    # 离开那一刻的结算也要：仓位拿到了那一刻
    assert funding["funding_time_ns"].tolist() == [t + 8 * i * hour for t in (START, back) for i in range(4)]  # fmt: skip

    # 1 月 1 日中午下架。那天整天的线已经取过、存着，也只用到中午
    assert got([0, noon]) == {"bars": 720, "funding": 2}
    # 1 月 2 日中午下架，那天还没取过：不完整的不存，存了别处会拿它当标准
    assert got([0, noon + 1440 * MIN]) == {"bars": 2160, "funding": 5}
    assert not load.rest_path(root, "BTCUSDT", date(2026, 1, 2)).exists()

    assert folder.exists()
    away = got([0, START], [START + 9 * 1440 * MIN, None])
    assert away["bars"] == 0 and "不在名单里" in away["note"] and not folder.exists()


def test_a_day_that_is_not_complete_is_not_kept(root):
    with Exchange(missing=[START // 10**6 + 60_000 * 700]).client() as client:
        with pytest.raises(load.AlignError, match="给了 1439 根"):
            fetch.fetch(client, root, BTC, DAY, DAY)
        with pytest.raises(load.AlignError, match="要已经过完"):
            fetch.fetch(client, root, BTC, DAY, datetime.now(UTC).date())
    assert not (root / "lake").exists() and not (root / "align").exists()
    # 被限频时停下，不重试
    replies = []
    limited = httpx.MockTransport(lambda r: replies.append(r) or httpx.Response(429))
    with httpx.Client(transport=limited) as client, pytest.raises(Exception, match="429"):
        fetch.fetch(client, root, BTC, DAY, DAY)
    assert len(replies) == 1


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


def test_a_rolling_replay_brings_its_list_along(tmp_path, files, capsys):
    """backtest --replay 把成员段写进 replay.json，命令行不用再给一遍 refdata。"""
    calls = {k: np.array(v, "<i8") for k, v in {"ts_ns": [START + MIN], "boot": [1], "warmup": [0], "n_targets": [1]}.items()}  # fmt: skip
    write_dataset(tmp_path / "calls", calls)
    write_dataset(tmp_path / "targets", {"ts_ns": np.array([START + MIN]), "instrument_id": np.array([7]), "weight": np.array([0.5])})  # fmt: skip
    core = np.array([(START + MIN, 3, 7, 0, 1, 0.0)], load.TARGET_WEIGHT)  # 离开的那一刻，按 0 算
    files["core"] = {"TargetWeight": core}
    argv = ("targets", "--replay", tmp_path, "core")
    (tmp_path / "replay.json").write_text('{"strategy_id": 3}')
    assert run(capsys, *argv)[0] == 1  # 成员固定的，差了就是差了
    (tmp_path / "replay.json").write_text(json.dumps({"strategy_id": 3, "members": {"7": [[0, START + MIN]]}}))  # fmt: skip
    assert run(capsys, *argv)[0] == 0


def test_backtest_fills_at_midnight_fall_on_the_right_day(tmp_path):
    """回测的挂单成交记在收盘时刻，主动成交记在开盘时刻，两种都可能正好是零点。"""
    rows = [(START, 1), (START, 0), (END, 1), (END, 0)]  # 前一天、当天、当天、后一天
    fills = {k: np.full(4, v, "<i8") for k, v in {"instrument_id": 1, "side": 1, "price": 5_000_000, "qty": 10}.items()}  # fmt: skip
    fills["ts_ns"], fills["is_maker"] = (np.array(x, "<i8") for x in zip(*rows, strict=True))
    fills["fee"] = np.array([1, 10, 100, 1000], "<i8")
    write_dataset(tmp_path / "fills", fills)
    write_dataset(tmp_path / "equity", {"time_ns": np.array([START, END]), "equity": np.array([1, 1])})  # fmt: skip
    (tmp_path / "result.json").write_text('{"equity": {"initial": "10000"}}')
    back, capital = load.backtest_book(tmp_path)
    # 模拟盘是同样四笔，各晚 300 毫秒；挂单那两笔在收盘前就成交了
    shift = np.where(fills["is_maker"] == 1, -300_000_000, 300_000_000)
    live = load.Book(fills | {"ts_ns": fills["ts_ns"] + shift}, back.equity)
    report = compare.compare_fills(live, back, {1: BTC}, capital, START, END, RULES)
    s = report.summary
    assert report.ok and report.diffs == []
    assert (s["live_fills"], s["backtest_fills"], s["live_fee"], s["backtest_fee"]) == (2, 2, 110, 110)  # fmt: skip


# ---- 库 ----


@pytest.fixture
def db(database_url, monkeypatch):
    monkeypatch.setenv("QUANT_DATABASE_URL", database_url)
    with cli.store.connect() as conn:
        conn.execute((REPO / "research/live/schema.sql").read_text())
        yield conn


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
    fills = same.fills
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

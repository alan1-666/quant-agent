"""从模拟盘到实盘，整条路走一遍：真行情、真回测程序、真的对齐比对、真签名、真的 trader。

只有「模拟盘」是造的：拿真回测程序从那天跑起（往前多给 7 天预热），成交晚 300 毫秒，写成 trader 的结果文件，
再用 ship 灌进库。门 5 比的是另一次回测，从 2020 年一路跑下来的，所以两边不是同一份输出：
它开始时手里早有仓位，模拟盘是空的。

模拟盘放在 2026 年 5 月，锁箱之前。要本机的三年行情和编好的程序，CI 上没有行情，会跳过。
"""

import json
import os
import signal
import subprocess
import tempfile
import time
from dataclasses import replace
from datetime import UTC, date, datetime, timedelta
from functools import cache
from pathlib import Path

import pytest
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from research.align import load
from research.approval import keys
from research.approval.approve import approve
from research.data import colfile
from research.gates import paper as gate
from research.live.pull import pull
from research.live.ship import ship
from research.mcp_server.server import DAY_NS, Config
from research.registry import build, store
from tests.live.conftest import fake_trader_config

REPO = Path(__file__).resolve().parents[2]
DATA = Path(os.environ.get("QUANT_DATA_DIR", REPO / "data/col"))
TRADER = REPO / "build/release/apps/trader/trader"
CFG = Config(database_url="", lockbox_start=date(2026, 6, 1), data_dir=DATA)
SEED = REPO / "strategies/seed/src/lib.rs"
WASM = REPO / "target/wasm32-unknown-unknown/release/strategy_module.wasm"
START = datetime(2026, 5, 7, tzinfo=UTC)  # 进模拟盘的那一刻
START_NS = int(START.timestamp()) * 10**9
HOUR = 3600 * 10**9
NOW = START_NS + 15 * DAY_NS + 5 * HOUR  # 建仓那天已经不在最近 14 天里
CAPITAL = 10_000 * 10**8
BOOT = START_NS - 60 * 10**9


def missing() -> str:
    if programs := [p.name for p in (CFG.backtest_bin, TRADER, WASM) if not p.exists()]:
        return f"先编好 build/release：没有 {'、'.join(programs)}"
    bars = DATA / "binance_um/BTCUSDT/bars"
    if not CFG.refdata.exists() or not bars.exists():
        return "本机没有行情"
    last = colfile.read_dataset(bars)["open_time_ns"][-1]
    return "" if last > START_NS + 24 * DAY_NS else f"本机的行情不到 {START:%Y-%m} 底"


pytestmark = pytest.mark.skipif(bool(missing()), reason=missing())


def run(params: dict, out: Path, wasm: Path = WASM) -> dict:
    code, stderr = CFG.run_backtest(CFG, wasm, params, out)
    assert code in (0, 3), stderr
    return {**json.loads((out / "result.json").read_text()), "risk_blocked": code == 3}


@cache
def paper_book(wasm: Path, start: datetime, capital: int, warmup: int) -> tuple[dict, dict]:
    """一个 start 那一刻空仓开始的模拟盘。策略要 warmup 天预热，从那么多天前跑起，到 start 正好开始下单。"""
    params = {"from": f"{start - timedelta(warmup):%Y-%m-%d}", "to": f"{CFG.lockbox_start}", "fee_mult": 1.0, "slip_mult": 1.0,
              "algo": "passive", "capital": capital, "leverage_bp": 10_000}  # fmt: skip
    with tempfile.TemporaryDirectory() as tmp:
        run(params, Path(tmp), wasm)
        book, _ = load.backtest_book(Path(tmp))
    return book.fills, book.equity


class Paper:
    """已经在模拟盘的候选，和它这段时间的结果。改掉哪一处，由各条测试自己来。"""

    def __init__(self, conn, folder: Path, wasm: Path = WASM, start: datetime = START, instrument: int = 1, warmup: int = 7):  # fmt: skip
        self.conn, self.folder, self.wasm, self.start, self.warmup = conn, folder, wasm, start, warmup  # fmt: skip
        self.cid = store.submit(conn, SEED.read_text(), build=lambda _: build.Result(wasm=wasm.read_bytes()))["id"]  # fmt: skip
        store.set_stage(conn, self.cid, "DEDUP", who="gates", why="过了 4 道门")
        self.sid = store.start_paper(conn, self.cid, account_id=101, capital=CAPITAL, leverage_bp=10_000, instruments=[instrument])  # fmt: skip
        conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (start,))

    def ship(self, *, strategy_id=None, capital=CAPITAL, keep_fill=lambda i: True, price=lambda side, p: p, off=(), now=NOW):  # fmt: skip
        who = {"account_id": 101, "mode": "paper", "strategy_id": strategy_id or self.sid}
        fills, equity = paper_book(self.wasm, self.start, capital, self.warmup)
        start = int(self.start.timestamp()) * 10**9
        rows = []
        for i in range(len(fills["ts_ns"])):
            f = {k: int(v[i]) for k, v in fills.items()}
            if not keep_fill(i) or (f["ts_ns"] - start) // DAY_NS in off or f["ts_ns"] > now:
                continue
            f |= {"ts_ns": f["ts_ns"] + 300_000_000, "is_maker": bool(f["is_maker"]), "price": price(f["side"], f["price"])}  # fmt: skip
            rows.append({"t": "fill", "seq": i + 1, "boot": BOOT, "cl_id": i + 1, **who, **f})
        for t, e in zip(equity["ts_ns"].tolist(), equity["equity"].tolist(), strict=True):
            if start <= t <= now and (t - start) // DAY_NS not in off:
                rows.append({"t": "equity", "ts_ns": t, "equity": e, "fees": 0, "funding": 0, **who})  # fmt: skip
        rows.sort(key=lambda r: r["ts_ns"])
        (self.folder / f"{BOOT}-000001.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))  # fmt: skip
        assert ship(self.conn, self.folder) == []

    def gate(self, now: int = NOW, cfg: Config = CFG) -> dict:
        got = gate.run_paper_gate(cfg, self.conn, self.cid, gate.aligned, now)
        print(gate.describe(self.cid, got))
        return got


@pytest.fixture
def on_paper(conn, tmp_path):
    (tmp_path / "results").mkdir()
    return Paper(conn, tmp_path / "results")


def strategy_event(root: Path, strategies: Path, public_key: str) -> dict:
    """起真的 trader，等它对策略目录给出第一个说法（装上了，还是拒绝了），然后让它正常退出。"""
    config = fake_trader_config(root)
    # 假网关的实盘账户不用配杠杆和凭证
    config["accounts"].append({"account_id": 7, "venue": "binance_um", "mode": "live", "gateway": {}})  # fmt: skip
    config |= {"strategies_dir": str(strategies), "public_keys": [public_key]}
    root.mkdir()
    (root / "trader.json").write_text(json.dumps(config))
    found = None
    with open(root / "log", "w") as log, subprocess.Popen([TRADER, "--config", root / "trader.json"], stderr=log) as p:  # fmt: skip
        try:
            deadline = time.monotonic() + 60
            while found is None and time.monotonic() < deadline and p.poll() is None:
                time.sleep(0.05)
                text = "".join(f.read_text() for f in (root / "results_dir").glob("*.jsonl"))
                lines = [json.loads(line) for line in text.splitlines(keepends=True) if line.endswith("\n")]  # fmt: skip
                found = next((r for r in lines if r["t"] == "event" and r["kind"] in ("strategy_loaded", "strategy_rejected")), None)  # fmt: skip
        finally:
            p.send_signal(signal.SIGTERM)
        assert p.wait(timeout=30) == 0, (root / "log").read_text()
    assert found, (root / "log").read_text()
    return found


def test_a_faithful_paper_run_gets_all_the_way_into_the_live_account(on_paper, conn, tmp_path):
    on_paper.ship()
    got = on_paper.gate()
    assert got["passed"], got["detail"]["failures"]
    assert got["detail"]["days"] == 15 and got["detail"]["start_ns"] == START_NS + DAY_NS
    assert got["detail"]["paper_fills"] > 50  # 真的有东西可比

    # 门 1 到 4 在 tests/gates 里测，这里直接记成过了
    for g in range(1, 5):
        conn.execute("insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, %s, 'x', true, '{}')", (on_paper.cid, g))  # fmt: skip
    params = {"from": "2023-01-01", "to": "2026-06-01", "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive"}  # fmt: skip
    job = store.enqueue_backtest(conn, on_paper.cid, params, "env")
    (tmp_path / "job").mkdir()
    store.finish_backtest(conn, job["id"], result=run(params, tmp_path / "job"))

    key = Ed25519PrivateKey.generate()
    approve(CFG, conn, on_paper.cid, stage="LIVE_SMALL", account_id=7, capital=500 * 10**8, leverage_bp=10_000, days=90,
            who="测试", sign=lambda p: keys.sign(key, p), ask=lambda prompt: prompt.splitlines()[1], show=lambda _: None)  # fmt: skip
    root = tmp_path / "strategies"
    lines, errors = pull(conn, root, time.time_ns())
    assert errors == [] and lines == [f"策略 {on_paper.sid}：写好了，LIVE_SMALL"]

    loaded = strategy_event(tmp_path / "a", root, keys.public_hex(key.public_key()))
    sha = store.get(conn, on_paper.cid)["wasm_sha256"]
    assert loaded["kind"] == "strategy_loaded" and loaded["scope"] == f"strategy:{on_paper.sid}"
    assert loaded["detail"] == {"account_id": 7, "mode": "live", "sha256": sha, "disabled": False}

    # 同一个目录，换成不认识的公钥：不许加载
    other = Ed25519PrivateKey.generate().public_key()
    refused = strategy_event(tmp_path / "b", root, keys.public_hex(other))
    assert refused["kind"] == "strategy_rejected" and "公钥" in refused["detail"]["why"]


@pytest.mark.parametrize(
    "spoil, why",
    [
        ({"keep_fill": lambda i: i % 2}, "落单占比是"),
        ({"price": lambda side, p: p + side * p // 1000}, "成交价差（基点）是 1"),
        ({"capital": CAPITAL // 2}, "持仓差是"),
        ({"off": (7, 8)}, "有 2 天没跑满，最近的是 2026-05-15，1440 分钟里只有 0 分钟"),
        ({"strategy_id": 99}, "账户 101 上还有策略 99（paper）的权益记录"),
    ],
    ids=["missed-orders", "bad-prices", "other-capital", "days-missing", "other-strategy"],
)
def test_a_paper_run_that_differs_is_stopped_with_the_reason(on_paper, conn, spoil, why):
    on_paper.ship(**spoil)
    got = on_paper.gate()
    assert not got["passed"] and why in "；".join(got["detail"]["failures"])
    saved = conn.execute("select passed, detail from gate_result where gate = 5").fetchone()
    assert saved == {"passed": False, "detail": got["detail"]}


@pytest.fixture(scope="module")
def weekly(tmp_path_factory) -> Path:
    """种子策略改成每 7 天才说一次话，和 research/batch02 里的写法一样。波动目标调小，免得中途被风控停住。"""
    source = SEED.read_text()
    for old, new in (
        ("        let closes:", "        if ctx.now_ns() % (7 * 86_400_000_000_000) != 0 {\n            return;\n        }\n        let closes:"),
        ("TARGET_DAILY_VOL: f64 = 0.02", "TARGET_DAILY_VOL: f64 = 0.008"),
    ):  # fmt: skip
        assert source.count(old) == 1
        source = source.replace(old, new)
    got = build.build(source)
    assert got.wasm, got.detail
    path = tmp_path_factory.mktemp("weekly") / "strategy.wasm"
    path.write_bytes(got.wasm)
    return path


def test_a_weekly_strategy_passes_whatever_day_it_starts(conn, tmp_path, weekly):
    """换仓日是 05-07、05-14。05-08 进来的要空等到 05-14，那几天回测拿着仓位，差出来的收益不能算它的，更不能永远算。"""
    late = Paper(conn, tmp_path, weekly, START + timedelta(1))
    late.ship(now=START_NS + 22 * DAY_NS + 5 * HOUR)
    got = late.gate(START_NS + 21 * DAY_NS + 5 * HOUR)  # 05-28，最近 14 天从 05-14 起，还差一点
    assert not got["passed"] and got["detail"]["days"] == 20
    assert "到 2026-05-14 00:01 才第一次成交" in got["detail"]["failures"][-1]
    assert "2026-05-29 以后再跑一次" in got["detail"]["failures"][-1]
    got = late.gate(START_NS + 22 * DAY_NS + 5 * HOUR)  # 照它说的，05-29 再来
    assert got["passed"], got["detail"]["failures"]
    assert got["detail"]["paper_fills"] == 2  # 05-21 和 05-28 两次换仓


def test_history_from_the_day_it_started_minus_the_warmup_is_enough(on_paper, tmp_path):
    """当月的行情是临时取的，给多长由人定。正好够 7 天预热的能过；少几天的要说行情不够，不能说模拟盘有偏差。"""
    on_paper.ship()

    def since(day: str) -> Config:
        first = int(datetime.fromisoformat(f"{day}T00:00+00:00").timestamp()) * 10**9
        for name, time_column in (("bars", "open_time_ns"), ("funding", "funding_time_ns")):
            columns = colfile.read_dataset(DATA / "binance_um/BTCUSDT" / name)
            keep = (columns[time_column] >= first) & (columns[time_column] <= NOW)
            colfile.write_dataset(tmp_path / day / "binance_um/BTCUSDT" / name, {k: v[keep] for k, v in columns.items()})  # fmt: skip
        return replace(CFG, data_dir=tmp_path / day)

    with pytest.raises(RuntimeError, match="同期回测还没开始交易.*行情从 2026-05-02 00:00 才有"):
        on_paper.gate(cfg=since("2026-05-02"))
    got = on_paper.gate(cfg=since("2026-04-30"))
    assert got["passed"], got["detail"]["failures"]


@pytest.fixture(scope="module")
def spot(tmp_path_factory) -> Path:
    """技能里的示例换成 Uniswap 的品种，回看两天整：均价上方满仓，下方空仓。"""
    text = (REPO / "agent/skills/strategy-research/SKILL.md").read_text()
    source = text.split("```rust\n")[1].split("```")[0]
    for old, new in (("InstrumentId = 1;", "InstrumentId = 3;"), ("N: usize = 50;", "N: usize = 48;")):  # fmt: skip
        assert source.count(old) == 1
        source = source.replace(old, new)
    got = build.build(source)
    assert got.wasm, got.detail
    path = tmp_path_factory.mktemp("spot") / "strategy.wasm"
    path.write_bytes(got.wasm)
    return path


@pytest.mark.parametrize("start", ["2025-01-26", "2025-02-20", "2025-03-22", "2025-04-20", "2025-05-09"])  # fmt: skip
def test_a_faithful_spot_run_passes_whatever_day_it_starts(conn, tmp_path, spot, start):
    """现货按本金和手里的权益里小的那个下单。同期回测要是带着上线之前的盈亏，一笔不差照做的模拟盘也对不上。"""
    bars = DATA / "uniswap_v3_arb/WETHUSDC_500/bars"
    begin = datetime.fromisoformat(start + "T00:00+00:00")
    now = int((begin + timedelta(days=16, hours=5)).timestamp()) * 10**9
    if not bars.exists() or colfile.read_dataset(bars)["open_time_ns"][-1] < now:
        pytest.skip("本机没有 Uniswap 的行情")
    book = Paper(conn, tmp_path, spot, begin, instrument=3, warmup=2)
    book.ship(now=now)
    got = book.gate(now)
    assert got["passed"], got["detail"]["failures"]
    assert got["detail"]["paper_fills"] == got["detail"]["backtest_fills"] > 5
    assert got["detail"]["metrics"]["unmatched"] == got["detail"]["metrics"]["fee_bp"] == 0

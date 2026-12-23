"""从模拟盘到实盘，整条路走一遍：真行情、真回测程序、真的对齐比对、真签名、真的 trader。

只有「模拟盘」是造的：拿真回测程序从那天跑起（往前多给 7 天预热），成交晚 300 毫秒，写成 trader 的结果文件，
再用 ship 灌进库。门 5 比的是另一次回测，从 2020 年一路跑下来的，所以两边不是同一份输出。

模拟盘放在 2026 年 5 月，锁箱之前。要本机的三年行情和编好的程序，CI 上没有行情，会跳过。
"""

import json
import os
import signal
import subprocess
import tempfile
import time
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

REPO = Path(__file__).resolve().parents[2]
DATA = Path(os.environ.get("QUANT_DATA_DIR", REPO / "data/col"))
TRADER = REPO / "build/release/apps/trader/trader"
CFG = Config(database_url="", lockbox_start=date(2026, 6, 1), data_dir=DATA)
SEED = REPO / "strategies/seed/src/lib.rs"
WASM = REPO / "target/wasm32-unknown-unknown/release/strategy_module.wasm"
START = datetime(2026, 5, 7, tzinfo=UTC)  # 进模拟盘的那一刻
START_NS = int(START.timestamp()) * 10**9
NOW = START_NS + 15 * DAY_NS + 5 * 3600 * 10**9  # 头一天建仓不算，再跑满 14 天以后的清晨
CAPITAL = 10_000 * 10**8
BOOT = START_NS - 60 * 10**9


def missing() -> str:
    if programs := [p.name for p in (CFG.backtest_bin, TRADER, WASM) if not p.exists()]:
        return f"先编好 build/release：没有 {'、'.join(programs)}"
    bars = DATA / "binance_um/BTCUSDT/bars"
    if not CFG.refdata.exists() or not bars.exists():
        return "本机没有行情"
    last = colfile.read_dataset(bars)["open_time_ns"][-1]
    return "" if last > NOW else f"本机的行情不到 {START:%Y-%m} 底"


pytestmark = pytest.mark.skipif(bool(missing()), reason=missing())


def run(params: dict, out: Path) -> dict:
    code, stderr = CFG.run_backtest(CFG, WASM, params, out)
    assert code in (0, 3), stderr
    return {**json.loads((out / "result.json").read_text()), "risk_blocked": code == 3}


@cache
def paper_book(capital: int) -> tuple[dict, dict]:
    """一个 START 那一刻空仓开始的模拟盘。种子策略要 7 天预热，从 7 天前跑起，到 START 正好开始下单。"""
    params = {"from": f"{START - timedelta(7):%Y-%m-%d}", "to": "2026-05-24", "fee_mult": 1.0, "slip_mult": 1.0,
              "algo": "passive", "capital": capital, "leverage_bp": 10_000}  # fmt: skip
    with tempfile.TemporaryDirectory() as tmp:
        run(params, Path(tmp))
        book, _ = load.backtest_book(Path(tmp))
    return book.fills, book.equity


class Paper:
    """已经在模拟盘的候选，和它这段时间的结果。改掉哪一处，由各条测试自己来。"""

    def __init__(self, conn, folder: Path):
        self.conn, self.folder = conn, folder
        self.cid = store.submit(conn, SEED.read_text(), build=lambda _: build.Result(wasm=WASM.read_bytes()))["id"]  # fmt: skip
        store.set_stage(conn, self.cid, "DEDUP", who="gates", why="过了 4 道门")
        self.sid = store.start_paper(conn, self.cid, account_id=101, capital=CAPITAL, leverage_bp=10_000, instruments=[1])  # fmt: skip
        conn.execute("update stage_change set created = %s where to_stage = 'PAPER'", (START,))

    def ship(self, *, strategy_id=None, capital=CAPITAL, keep_fill=lambda i: True, price=lambda side, p: p, off=()):  # fmt: skip
        who = {"account_id": 101, "mode": "paper", "strategy_id": strategy_id or self.sid}
        fills, equity = paper_book(capital)
        rows = []
        for i in range(len(fills["ts_ns"])):
            f = {k: int(v[i]) for k, v in fills.items()}
            if not keep_fill(i) or (f["ts_ns"] - START_NS) // DAY_NS in off:
                continue
            f |= {"ts_ns": f["ts_ns"] + 300_000_000, "is_maker": bool(f["is_maker"]), "price": price(f["side"], f["price"])}  # fmt: skip
            rows.append({"t": "fill", "seq": i + 1, "boot": BOOT, "cl_id": i + 1, **who, **f})
        for t, e in zip(equity["ts_ns"].tolist(), equity["equity"].tolist(), strict=True):
            if t >= START_NS and (t - START_NS) // DAY_NS not in off:
                rows.append({"t": "equity", "ts_ns": t, "equity": e, "fees": 0, "funding": 0, **who})  # fmt: skip
        rows.sort(key=lambda r: r["ts_ns"])
        (self.folder / f"{BOOT}-000001.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))  # fmt: skip
        assert ship(self.conn, self.folder) == []

    def gate(self) -> dict:
        return gate.run_paper_gate(CFG, self.conn, self.cid, gate.aligned, NOW)


@pytest.fixture
def on_paper(conn, tmp_path):
    (tmp_path / "results").mkdir()
    return Paper(conn, tmp_path / "results")


def strategy_event(root: Path, strategies: Path, public_key: str) -> dict:
    """起真的 trader，等它对策略目录给出第一个说法（装上了，还是拒绝了），然后让它正常退出。"""
    config = json.loads((REPO / "config/trader.example.json").read_text())
    account = config["accounts"][0]
    live = {k: v for k, v in account.items() if k != "paper_cash"} | {"account_id": 7, "mode": "live", "gateway": {}}  # fmt: skip
    config |= {k: str(root / k) for k in ("state_dir", "record_dir", "results_dir")}
    config |= {"refdata": str(CFG.refdata), "strategies_dir": str(strategies), "admin_port": 0, "min_free_gb": 0,
               "public_keys": [public_key], "accounts": [account, live]}  # fmt: skip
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
    print(gate.describe(on_paper.cid, got))
    assert got["passed"], got["detail"]["failures"]
    assert got["detail"]["days"] == 14 and got["detail"]["start_ns"] == START_NS + DAY_NS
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
    print(gate.describe(on_paper.cid, got))
    assert not got["passed"] and why in "；".join(got["detail"]["failures"])
    saved = conn.execute("select passed, detail from gate_result where gate = 5").fetchone()
    assert saved == {"passed": False, "detail": got["detail"]}

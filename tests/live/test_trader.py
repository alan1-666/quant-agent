"""trader 写出来的东西，Python 这边真的能用：结果文件灌进库，策略目标和离线重放对齐。

要先编好 C++（build/release），没有就跳过。
"""

import json
import os
import signal
import subprocess
import time
import urllib.request
from pathlib import Path

import pytest

from research.align.__main__ import main as align
from research.live.ship import ship

REPO = Path(__file__).resolve().parents[2]
APPS = REPO / "build/release/apps"
TRADER, TRADER_TEST = APPS / "trader/trader", APPS / "trader/trader_test"
pytestmark = pytest.mark.skipif(not TRADER_TEST.exists(), reason="先编好 build/release")


@pytest.fixture
def session(tmp_path):
    """端到端测试跑一遍主链路（种子策略、模拟账户），把现场留下来。"""
    subprocess.run(
        [TRADER_TEST, "--gtest_filter=EndToEnd.SeedStrategyWarmsUpTradesAndReplays"],
        env=os.environ | {"QUANT_TRADER_KEEP": str(tmp_path)}, check=True, capture_output=True, timeout=120,
    )  # fmt: skip
    return tmp_path


def rows(session, kind):
    text = "".join(p.read_text() for p in sorted((session / "results").glob("*.jsonl")))
    return [r for r in map(json.loads, text.splitlines()) if r["t"] == kind]


def test_results_ship_into_the_database(conn, session):
    assert ship(conn, session / "results") == []
    for kind in ("fill", "equity", "event"):
        wrote = [{k: v for k, v in r.items() if k != "t"} for r in rows(session, kind)]
        got = conn.execute(f"select * from live_{kind}").fetchall()
        key = lambda r: (r["ts_ns"], r.get("seq", 0))  # noqa: E731
        assert wrote and sorted(got, key=key) == sorted(wrote, key=key)
    assert {r["mode"] for r in rows(session, "fill")} == {"paper"}


def test_targets_match_an_offline_replay(session):
    (log,) = (session / "state/inputs").iterdir()
    (core,) = (session / "state").glob("core-*.rec")
    out = session / "replay"
    subprocess.run(
        [APPS / "backtest/backtest", "--replay", log, "--strategy", session / "strategies/strategies.d/3/strategy.wasm",
         "--out", out], check=True, capture_output=True, timeout=60,
    )  # fmt: skip
    assert align(["targets", "--replay", str(out), str(core)]) == 0


def test_the_real_program_stops_on_sigterm_and_replays(tmp_path):
    config = json.loads((REPO / "config/trader.example.json").read_text())
    refdata = {"id": 1, "venue": "binance_um", "kind": "perp", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3,
               "tick": "0.10", "lot": "0.001", "min_notional": "50", "maker_fee": "0.0002", "taker_fee": "0.0005",
               "slippage": "0.0002"}  # fmt: skip
    (tmp_path / "refdata.json").write_text(json.dumps({"instruments": [refdata]}))
    config |= {
        k: str(tmp_path / k) for k in ("strategies_dir", "state_dir", "record_dir", "results_dir")
    }
    config |= {"refdata": str(tmp_path / "refdata.json"), "admin_port": 0, "min_free_gb": 0}
    (tmp_path / "strategies_dir/strategies.d").mkdir(parents=True)
    path = tmp_path / "trader.json"
    path.write_text(json.dumps(config))

    with subprocess.Popen([TRADER, "--config", path], stderr=subprocess.PIPE, text=True) as p:
        try:
            port = next(line for line in p.stderr if "127.0.0.1:" in line).rsplit(":", 1)[1].strip()
            deadline = time.monotonic() + 30
            while True:
                with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=5) as r:
                    seen = 'stage="frame_to_core_done"' in r.read().decode()
                if seen or time.monotonic() > deadline:
                    break
                time.sleep(0.05)
            assert seen
        finally:
            p.send_signal(signal.SIGTERM)
        assert p.wait(timeout=30) == 0

    (rec,) = (tmp_path / "state_dir").glob("core-*.rec")
    replay = subprocess.run(
        [TRADER, "--config", path, "--replay-core", rec], capture_output=True, text=True, timeout=60
    )
    assert replay.returncode == 0, replay.stderr

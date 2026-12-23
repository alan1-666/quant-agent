import json
import os
import time
import uuid

import numpy as np
import psycopg
import pytest

from research.chain import univ3
from research.data.colfile import write_dataset
from research.ops import __main__ as ops
from research.registry import store

pytestmark = pytest.mark.skipif("QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres")

NOON = 1_800_000_000 // 86_400 * 86_400 + 12 * 3600  # 某天 UTC 中午


@pytest.fixture
def conn():
    c = store.connect()
    schema = f"test_{uuid.uuid4().hex[:12]}"
    c.execute(f"create schema {schema}")
    c.execute(f"set search_path to {schema}")
    ops.init(c)
    yield c
    c.execute(f"drop schema {schema} cascade")
    c.close()


def lake(tmp_path, record_age_h=1.0, index_age_h=1.0, bars_age_h=1.0, chunks=3, now=None):
    now = now or time.time()
    hl = tmp_path / "lake/hyperliquid"
    hl.mkdir(parents=True)
    (hl / "state.json").write_text(json.dumps({"run_ms": (now - record_age_h * 3600) * 1000}))
    pool = tmp_path / "lake/uniswap_v3_arb" / univ3.NAME
    pool.mkdir(parents=True)
    for i in range(chunks):
        f = pool / f"{(100 + i) * univ3.CHUNK}.parquet"
        f.touch()
        os.utime(f, (now - index_age_h * 3600,) * 2)
    bars = tmp_path / "col/uniswap_v3_arb" / univ3.NAME / "bars"
    write_dataset(bars, {"close": np.array([1])})
    os.utime(bars / "meta.json", (now - bars_age_h * 3600,) * 2)
    return tmp_path


class FakeCtl:
    def __init__(self, failed=(), restarting=(), state="active", enabled="enabled", started=0):
        self.units = {"failed": failed, "auto-restart": restarting}
        self.state, self.enabled, self.started = state, enabled, started

    def __call__(self, *args):
        if args[0] == "list-units":
            # 和 systemd 一样：在等自动重启的不算 failed，要按子状态点名才列出来
            [states] = [a.removeprefix("--state=") for a in args if a.startswith("--state=")]
            return "".join(
                f"{u} loaded 状态 {s} 说明\n" for s in states.split(",") for u in self.units[s]
            )
        assert args[0] == "show"
        return f"UnitFileState={self.enabled}\nActiveState={self.state}\nActiveEnterTimestamp=@{self.started}\n"


def table(conn) -> dict[str, tuple[bool, str]]:
    return {r["name"]: (r["ok"], r["detail"]) for r in conn.execute("select * from ops_check")}


def test_a_healthy_data_machine(conn, tmp_path):
    ops.check(conn, "data", lake(tmp_path), FakeCtl())
    assert table(conn) == {n: (True, "正常") for n in ("hl-record", "chain-index", "units-data")}


def test_record_and_index_gaps_are_seen(conn, tmp_path):
    root = lake(tmp_path, record_age_h=27, index_age_h=30)
    (root / "lake/uniswap_v3_arb" / univ3.NAME / f"{101 * univ3.CHUNK}.parquet").unlink()
    ops.check(conn, "data", root, FakeCtl(failed=["quant-hl-record.service", "quant-backup.service"]))  # fmt: skip
    t = table(conn)
    assert t["hl-record"] == (False, "上次录制是 27 小时前；上一轮录制有洞或有品种失败，看 journalctl -u quant-hl-record")  # fmt: skip
    assert t["chain-index"] == (False, "最近一段是 30 小时前拉到的；中间缺 1 段")
    assert t["units-data"] == (False, "quant-backup.service 失败了")  # 录制的失败不重复报


def test_later_index_steps_failing_forever_are_seen(conn, tmp_path):
    """事件照常在增加，但取 gas 价或转 K 线一直失败：服务停在等自动重启，不是 failed。"""
    root = lake(tmp_path, bars_age_h=30)
    ops.check(conn, "data", root, FakeCtl(restarting=["quant-chain-index.service"]))
    t = table(conn)
    assert t["chain-index"] == (False, "K 线是 30 小时前转的，看 journalctl -u quant-chain-index")
    assert t["units-data"] == (False, "quant-chain-index.service 失败了")
    (root / "col/uniswap_v3_arb" / univ3.NAME / "bars/meta.json").unlink()
    ops.check(conn, "data", root, FakeCtl())
    assert table(conn)["chain-index"] == (False, "事件有了，还没转出 K 线")


def test_nothing_recorded_yet_is_a_problem_and_a_broken_check_is_reported(conn, tmp_path):
    (tmp_path / "lake/hyperliquid").mkdir(parents=True)
    (tmp_path / "lake/hyperliquid/state.json").write_text("{坏的")
    ops.check(conn, "data", tmp_path, FakeCtl())
    t = table(conn)
    assert t["hl-record"][1].startswith("查不了：") and not t["hl-record"][0]
    assert t["chain-index"] == (False, "还没有数据")
    assert t["units-data"][0]


def spend(conn, at_s, cost="0.1", source="openevolve"):
    conn.execute("insert into llm_usage values (%s, 'r', %s, 'm', 1, 1, %s, to_timestamp(%s))", (source, uuid.uuid4().hex, cost, at_s))  # fmt: skip


def test_evolve_running_stuck_dead_and_switched_off(conn):
    def go(**kw):
        return ops.check_evolve(conn, NOON, FakeCtl(**kw))

    spend(conn, NOON - 3 * 3600)
    spend(conn, NOON - 60, source="harness")  # 别人花的钱不能证明循环活着
    assert go() == ["服务在跑，但 3.0 小时没有调过模型"]
    assert go(started=NOON - 3600) == []  # 刚重启过，再等等
    spend(conn, NOON - 3600)
    assert go() == []
    assert go(state="failed") == ["服务没在跑（failed），看 journalctl -u quant-evolve"]
    assert go(state="failed", enabled="disabled") is None


def test_evolve_gets_time_to_resume_after_midnight(conn):
    midnight = NOON - 12 * 3600
    spend(conn, midnight - 5 * 3600)
    assert ops.check_evolve(conn, midnight + 3600, FakeCtl()) == []
    assert ops.check_evolve(conn, midnight + 3 * 3600, FakeCtl()) == ["服务在跑，但 3.0 小时没有调过模型"]  # fmt: skip


def test_evolve_resting_on_the_budget_is_fine(conn):
    conn.execute("insert into llm_usage values ('openevolve', 'r', 'x', 'm', 1, 1, 10, now())")
    # 预算按库里的今天算，这里只要「最近一笔已经很久」加「今天到顶」同时成立
    assert ops.check_evolve(conn, time.time() + 90_000, FakeCtl()) == []


def test_switching_the_loop_off_removes_its_row(conn, tmp_path):
    ops.check(conn, "agent", tmp_path, FakeCtl(state="failed"))
    assert not table(conn)["evolve"][0]
    ops.check(conn, "agent", tmp_path, FakeCtl(enabled="disabled", state="inactive"))
    assert set(table(conn)) == {"units-agent"}


def test_init_can_run_twice_and_keeps_data(conn):
    ops.save(conn, "x", [])
    ops.init(conn)
    assert table(conn) == {"x": (True, "正常")}
    with pytest.raises(psycopg.errors.NotNullViolation):
        conn.execute("insert into ops_check (name) values ('y')")

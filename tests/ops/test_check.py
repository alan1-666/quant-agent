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

NOON = 1_800_000_000 // 86_400 * 86_400 + 12 * 3600  # 某天 UTC 中午


@pytest.fixture
def conn(database_url):
    with store.connect(database_url) as c:
        ops.init(c)
        yield c


def lake(tmp_path, record_age_h=1.0, index_age_h=1.0, bars_age_h=1.0, chunks=3, now=None, book_age_h=0.1):  # fmt: skip
    now = now or time.time()
    for d, age_h in (
        ("hyperliquid", record_age_h),
        ("hyperliquid_xyz", 1.0),
        ("books", book_age_h),
    ):
        (tmp_path / "lake" / d).mkdir(parents=True)
        (tmp_path / "lake" / d / "state.json").write_text(
            json.dumps({"run_ms": (now - age_h * 3600) * 1000})
        )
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
        have = {"UnitFileState": self.enabled, "ActiveState": self.state, "ActiveEnterTimestamp": f"@{self.started}"}  # fmt: skip
        return "".join(f"{k}={have[k]}\n" for k in args[args.index("-p") + 1].split(","))


def table(conn) -> dict[str, tuple[bool, str]]:
    return {r["name"]: (r["ok"], r["detail"]) for r in conn.execute("select * from ops_check")}


def test_a_healthy_data_machine(conn, tmp_path):
    ops.check(conn, "data", lake(tmp_path), FakeCtl())
    names = ("hl-record", "hl-record-xyz", "book-record", "chain-index", "units-data")
    assert table(conn) == {n: (True, "正常") for n in names}


def test_the_index_is_not_reported_once_its_timer_is_off(conn, tmp_path):
    root = lake(tmp_path, index_age_h=300)
    ops.check(conn, "data", root, FakeCtl())
    assert not table(conn)["chain-index"][0]
    ops.check(conn, "data", root, FakeCtl(enabled="disabled"))
    assert "chain-index" not in table(conn)


def test_each_recorder_reports_its_own_failure(conn, tmp_path):
    ops.check(conn, "data", lake(tmp_path), FakeCtl(failed=["quant-hl-record-xyz.service"]))
    t = table(conn)
    assert t["hl-record-xyz"] == (False, "上一轮录制有洞或有品种失败，看 journalctl -u quant-hl-record-xyz")  # fmt: skip
    assert t["hl-record"][0] and t["units-data"][0]


def test_books_are_stale_after_an_hour_not_a_day(conn, tmp_path):
    ops.check(conn, "data", lake(tmp_path, record_age_h=2, book_age_h=2), FakeCtl())
    t = table(conn)
    assert t["book-record"] == (False, "上次录制是 2 小时前") and t["hl-record"][0]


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


def loop(conn, state="running", reason="", beat_s=NOON, run="seed-1"):
    conn.execute(
        "insert into evolve_run (run_id, state, reason, heartbeat, iteration, iterations, prompt_version, env_sha256, config) "
        "values (%s, %s, %s, to_timestamp(%s), 40, 200, 'v', 'e', '{}') "
        "on conflict (run_id) do update set state = excluded.state, reason = excluded.reason, heartbeat = excluded.heartbeat",
        (run, state, reason, beat_s),
    )


def test_evolve_running_stuck_dead_and_switched_off(conn):
    def go(**kw):
        return ops.check_evolve(conn, NOON, FakeCtl(**kw))

    assert go() == ["服务在跑，但库里没有它的运行记录"]
    loop(conn)
    spend(conn, NOON - 3 * 3600)
    spend(conn, NOON - 60, source="harness")  # 别人花的钱不能证明循环活着
    assert go() == ["服务在跑，但 3.0 小时没有调过模型"]  # 心跳是新的也不行：进程活着，没干活
    assert go(started=NOON - 3600) == []  # 刚重启过，再等等
    loop(conn, "waiting_upstream", "HTTP 503")
    assert go() == ["服务在跑，但 3.0 小时没有调过模型，在等模型接口：HTTP 503"]
    spend(conn, NOON - 3600)
    assert go() == []
    assert go(state="failed") == ["服务没在跑（failed），看 journalctl -u quant-evolve"]
    assert go(state="failed", enabled="disabled") is None


def test_evolve_heartbeat(conn):
    spend(conn, NOON - 60)
    loop(conn, beat_s=NOON - 15 * 60)  # 启动时给种子打分要几分钟，不报
    assert ops.check_evolve(conn, NOON, FakeCtl()) == []
    loop(conn, beat_s=NOON - 25 * 60)
    assert ops.check_evolve(conn, NOON, FakeCtl()) == ["服务在跑，但 seed-1 已经 25 分钟没有报过状态"]  # fmt: skip


def test_evolve_says_why_it_is_not_working(conn):
    """看最近在动的那次运行。以前跑完的、出过错的不算。"""

    def go(**kw):
        return ops.check_evolve(conn, NOON, FakeCtl(**kw))

    spend(conn, NOON - 60)
    loop(conn, "failed", "旧的错", NOON - 86_400, run="old")
    loop(conn, "paused_budget", "今天已花 10 美元，上限 10")
    assert go() == ["seed-1 因为预算暂停着：今天已花 10 美元，上限 10"]
    loop(conn, "failed", "种子评不出分")
    # 出错退出以后 systemd 在等着重新拉起，这时要看到的是为什么出错
    assert go(state="activating") == ["seed-1 出错停下了：种子评不出分"]
    loop(conn, "finished")
    assert go(state="inactive") == ["seed-1 跑完了 40 次，要接着跑就换个 run 名字或者调大 iterations"]  # fmt: skip
    loop(conn, "stopped")
    assert go(state="inactive") == ["服务没在跑（inactive），看 journalctl -u quant-evolve"]
    loop(conn)
    assert go() == []


def test_evolve_gets_time_to_resume_after_midnight(conn):
    midnight = NOON - 12 * 3600
    spend(conn, midnight - 5 * 3600)
    for hours, problems in ((1, []), (3, ["服务在跑，但 3.0 小时没有调过模型"])):
        loop(conn, beat_s=midnight + hours * 3600)
        assert ops.check_evolve(conn, midnight + hours * 3600, FakeCtl()) == problems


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

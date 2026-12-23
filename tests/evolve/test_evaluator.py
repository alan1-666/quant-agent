"""评估函数。编译和回测用 tests/gates 里的假货，数它们被调了几次。"""

import json
import os
import subprocess
import threading
import time
from dataclasses import replace

import pytest

from research.evolve import evaluator
from research.evolve.run import init_schema
from research.registry import store
from tests.gates.test_gates import fake_build, fake_run, source
from tests.gates.test_gates import world as gates_world  # noqa: F401  借它的夹具

pytestmark = pytest.mark.skipif("QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres")


@pytest.fixture
def counted(gates_world):  # noqa: F811
    cfg, conn = gates_world
    init_schema(conn)
    calls = {"build": 0, "backtest": 0}

    def build(src):
        calls["build"] += 1
        time.sleep(0.2)
        return fake_build(src)

    def run(*args):
        calls["backtest"] += 1
        time.sleep(0.2)
        return fake_run(*args)

    return replace(cfg, build=build, run_backtest=run), conn, calls


def test_the_same_source_is_built_and_run_once(counted):
    cfg, conn, calls = counted
    first = evaluator.grade(cfg, conn, source(), {"via": "a"})
    assert evaluator.grade(cfg, conn, source(), {"via": "b"}) == first
    assert calls == {"build": 1, "backtest": 1}
    assert first["score"] > 0.5 and first["failure"] is None
    assert store.get(conn, first["candidate_id"])["origin"] == {"via": "a"}
    # 引擎或数据变了就重新算
    cfg.refdata.write_text(cfg.refdata.read_text() + "\n")
    evaluator.grade(cfg, conn, source(), {})
    assert calls["backtest"] == 2


def test_two_workers_with_the_same_source_share_the_work(counted):
    cfg, conn, calls = counted
    out, schema = [], conn.execute("select current_schema() as s").fetchone()["s"]

    def work():
        with store.connect(cfg.database_url) as c:
            c.execute(f"set search_path to {schema}")
            out.append(evaluator.grade(cfg, c, source(), {}))

    threads = [threading.Thread(target=work) for _ in range(3)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert len(out) == 3 and out[0] == out[1] == out[2]
    assert calls == {"build": 1, "backtest": 1}


def hang(*args):
    raise subprocess.TimeoutExpired("backtest", 600)


@pytest.mark.parametrize(
    "src, run, failure, word",
    [
        ("语法错", fake_run, "compile", "cannot find value `x`"),
        ('const K: &str = include_str!("/etc/passwd");', fake_run, "source_check", "include_str"),
        (source(PANIC=1.0), fake_run, "trap", "index out of bounds"),
        (source(), lambda *a: (4, "回测失败：qs_on_bar 出错：all fuel consumed by WebAssembly"), "fuel", "all fuel"),
        (source(), hang, "timeout", "超过 600 秒"),
        (source(FILLS=20.0), fake_run, "no_score", "只成交了 20 笔"),
    ],
)  # fmt: skip
def test_every_failure_is_zero_with_its_kind_and_original_text(counted, src, run, failure, word):
    cfg, conn, _ = counted
    got = evaluator.grade(replace(cfg, run_backtest=run), conn, src, {})
    assert (got["score"], got["raw"], got["failure"]) == (0.0, None, failure) and word in got["reason"]  # fmt: skip
    kept = conn.execute("select failure, reason from evolve_eval").fetchone()
    assert (kept["failure"], kept["reason"]) == (failure, got["reason"])


def test_a_null_character_cannot_break_the_database(counted):
    cfg, conn, calls = counted
    assert evaluator.grade(cfg, conn, "fn a() {}\0", {})["failure"] == "source_check"
    broken = replace(cfg, run_backtest=lambda *a: (4, "回测失败：策略 panic：\0"))
    assert evaluator.grade(broken, conn, source(), {})["reason"].endswith("panic：")


def test_a_broken_machine_is_not_recorded_against_the_source(counted):
    cfg, conn, _ = counted
    with pytest.raises(RuntimeError, match="打不开"):
        evaluator.grade(replace(cfg, run_backtest=lambda *a: (1, "打不开 close.bin")), conn, source(), {})  # fmt: skip
    assert conn.execute("select * from evolve_eval").fetchall() == []


# ---- 子进程


def test_an_evaluation_past_its_limit_is_killed_with_everything_it_started(monkeypatch, tmp_path):
    pidfile = tmp_path / "pid"
    script = tmp_path / "python"  # 冒充解释器：拉起一个孙进程，然后不回来
    script.write_text(f"#!/bin/sh\nsleep 60 &\necho $! > {pidfile}\nwait\n")
    script.chmod(0o755)
    monkeypatch.setattr(evaluator.sys, "executable", str(script))
    got = evaluator.run_isolated("x.rs", {}, "e", timeout_s=1)
    assert got == {"failure": "timeout", "reason": "评估超过 1 秒，被停掉了"}
    time.sleep(0.2)
    with pytest.raises(ProcessLookupError):
        os.kill(int(pidfile.read_text()), 0)


def test_environment_trouble_is_logged_but_not_shown_to_the_model(monkeypatch, caplog):
    pytest.importorskip("openevolve", reason="需要 uv sync --group evolve")
    monkeypatch.setattr(evaluator, "run_isolated", lambda *a: {"failure": "env", "reason": "连不上 db.internal"})  # fmt: skip
    got = evaluator.evaluate("x.rs", {}, "e", 1)
    assert got.metrics == {"combined_score": 0.0, "failure": "env"}
    assert "db.internal" in caplog.text and "db.internal" not in json.dumps(got.artifacts)


def test_running_evaluations_never_share_a_build_directory(monkeypatch, tmp_path):
    monkeypatch.setattr(evaluator, "SLOTS", tmp_path)
    first = evaluator._take_slot()
    held = evaluator._slot_lock
    second = evaluator._take_slot()
    assert (first.name, second.name) == ("0", "1")
    held.close()
    assert evaluator._take_slot().name == "0"  # 用完的可以再用

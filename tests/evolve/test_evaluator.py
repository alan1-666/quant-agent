"""评估函数。编译和回测用 tests/gates 里的假货，数它们被调了几次。"""

import json
import os
import shutil
import subprocess
import sys
import threading
import time
from dataclasses import replace
from datetime import date

import numpy as np
import pytest

from research.data import colfile
from research.evolve import evaluator
from research.evolve.run import init_schema
from research.mcp_server.server import DAY_NS, REPO, Config
from research.registry import store
from tests.evolve.conftest import alive, until
from tests.gates.test_gates import fake_build, fake_run, source
from tests.gates.test_gates import world as gates_world  # noqa: F401  借它的夹具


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
    first = evaluator.grade(cfg, conn, source(), {"via": "a"}, "e")
    assert evaluator.grade(cfg, conn, source(), {"via": "b"}, "e") == first
    assert calls == {"build": 1, "backtest": 1}
    assert first["score"] > 0.5 and first["failure"] is None
    assert store.get(conn, first["candidate_id"])["origin"] == {"via": "a"}
    # 引擎或数据变了就重新算
    evaluator.grade(cfg, conn, source(), {}, "e2")
    assert calls["backtest"] == 2


def test_two_workers_with_the_same_source_share_the_work(counted):
    cfg, _, calls = counted
    out = []

    def work():
        with store.connect(cfg.database_url) as c:
            out.append(evaluator.grade(cfg, c, source(), {}, "e"))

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
    got = evaluator.grade(replace(cfg, run_backtest=run), conn, src, {}, "e")
    assert (got["score"], got["raw"], got["failure"]) == (0.0, None, failure) and word in got["reason"]  # fmt: skip
    kept = conn.execute("select failure, reason from evolve_eval").fetchone()
    assert (kept["failure"], kept["reason"]) == (failure, got["reason"])


def test_a_null_character_cannot_break_the_database(counted):
    cfg, conn, calls = counted
    assert evaluator.grade(cfg, conn, "fn a() {}\0", {}, "e")["failure"] == "source_check"
    broken = replace(cfg, run_backtest=lambda *a: (4, "回测失败：策略 panic：\0"))
    assert evaluator.grade(broken, conn, source(), {}, "e")["reason"].endswith("panic：")


def test_a_broken_machine_is_not_recorded_against_the_source(counted):
    cfg, conn, _ = counted
    with pytest.raises(RuntimeError, match="打不开"):
        evaluator.grade(replace(cfg, run_backtest=lambda *a: (1, "打不开 close.bin")), conn, source(), {}, "e")  # fmt: skip
    assert conn.execute("select * from evolve_eval").fetchall() == []


# ---- 环境的指纹


def test_only_what_the_score_reads_changes_the_fingerprint(tmp_path):
    day = DAY_NS
    end = (date(2026, 6, 1) - date(1970, 1, 1)).days * day
    refdata = [{"id": 1, "venue": "v", "symbol": "A", "fee": "1"}, {"id": 2, "venue": "v", "symbol": "B", "fee": "1"}]  # fmt: skip
    cfg = Config("", date(2026, 6, 1), data_dir=tmp_path / "col", refdata=tmp_path / "refdata.json")

    def write(symbol, name, times, values):
        column = "open_time_ns" if name == "bars" else "funding_time_ns"
        colfile.write_dataset(tmp_path / "col/v" / symbol / name, {column: np.array(times, "<i8"), "x": np.array(values, "<i8")})  # fmt: skip

    def now() -> str:
        cfg.refdata.write_text(json.dumps({"instruments": refdata}))
        return evaluator.env_sha256(cfg, [1])

    write("A", "bars", [end - 2, end - 1], [5, 6])
    write("A", "funding", [end], [7])
    write("B", "bars", [end - 2], [5])
    first = now()

    # 定时任务做的事都不算变：别的品种随便改，自己的整份重写，锁箱开始之后往后追加
    write("B", "bars", [end - 2, end - 1], [8, 9])
    refdata[1]["fee"] = "2"
    refdata.append({"id": 3})
    write("A", "bars", [end - 2, end - 1, end + 1], [5, 6, 99])
    write("A", "funding", [end, end + 1], [7, 99])
    for f in (tmp_path / "col").rglob("*.bin"):
        os.utime(f, (1, 1))
    assert now() == first

    # 训练段里的数、品种信息变了才算。零点整结算的那笔资金费算训练段的
    write("A", "bars", [end - 2, end - 1], [5, 60])
    assert now() != first
    write("A", "bars", [end - 2, end - 1], [5, 6])
    write("A", "funding", [end], [70])
    assert now() != first
    write("A", "funding", [end], [7])
    assert now() == first
    refdata[0]["fee"] = "2"
    assert now() != first

    # 股票合约还要看分红、拆股：自己的、锁箱之前的才算
    refdata[0]["market"] = "EQUITY"

    def with_actions(*actions) -> str:
        rows = [
            {"venue": "v", "symbol": s, "effective_ns": at, "amount": x} for s, at, x in actions
        ]
        (tmp_path / "corp_actions.json").write_text(
            json.dumps({"through_ns": len(rows), "actions": rows})
        )
        return now()

    stock = with_actions(("A", end - 1, "0.5"))
    assert with_actions(("A", end - 1, "0.5"), ("B", end - 1, "9"), ("A", end + 1, "9")) == stock
    assert with_actions(("A", end - 1, "0.6")) != stock

    with pytest.raises(ValueError, match="没有编号 9"):
        evaluator.env_sha256(cfg, [9])
    shutil.rmtree(tmp_path / "col/v/A")
    with pytest.raises(ValueError, match="A 没有行情数据"):
        now()


def test_the_instruments_come_from_the_part_the_model_cannot_touch():
    seed = (REPO / "strategies/seed/src/lib.rs").read_text()
    assert evaluator.instruments(seed) == [1]
    two = seed.replace("vec![BTCUSDT]", "vec![ETH, BTCUSDT]")
    with pytest.raises(ValueError, match="认不出"):  # ETH 没有编号，不能装作只有一个
        evaluator.instruments(two)
    assert evaluator.instruments(two.replace("const BTC", "const ETH: InstrumentId = 5;\nconst BTC")) == [1, 5]  # fmt: skip
    # 写在可改区域里的不算，写成数字的认不出就报错
    assert evaluator.instruments(seed.replace("const LOOK", "const X: InstrumentId = 7;\nconst LOOK", 1)) == [1]  # fmt: skip
    with pytest.raises(ValueError, match="认不出"):
        evaluator.instruments(seed.replace("vec![BTCUSDT]", "vec![1]"))


# ---- 子进程


def test_a_killed_worker_takes_its_build_with_it(world, tmp_path, monkeypatch):
    """工作进程在编译时被强杀，评估进程和它拉起的 cargo 都要跟着退出，不能留下来占着编译目录。"""
    pidfile, fake = tmp_path / "pid", tmp_path / "bin/cargo"
    fake.parent.mkdir()
    fake.write_text(f"#!/bin/sh\necho $PPID $$ > {pidfile}.part\nmv {pidfile}.part {pidfile}\nexec sleep 60\n")  # fmt: skip
    fake.chmod(0o755)
    monkeypatch.setenv("PATH", f"{fake.parent}:{os.environ['PATH']}")
    seed = REPO / "strategies/seed/src/lib.rs"
    args = (str(seed), {}, [1], evaluator.env_sha256(Config.from_env(), [1]), 900.0)
    code = f"from research.evolve import evaluator; print(evaluator.run_isolated(*{args!r}))"
    worker = subprocess.Popen([sys.executable, "-c", code], cwd=REPO, stdout=subprocess.PIPE, text=True)  # fmt: skip
    try:
        until(lambda: pidfile.exists() or worker.poll() is not None, "没走到编译这一步", 60)
        assert worker.poll() is None, worker.stdout.read()
        pids = [int(x) for x in pidfile.read_text().split()]
        assert all(alive(p) for p in pids)
        worker.kill()
        worker.wait()
        until(lambda: not any(alive(p) for p in pids), "工作进程没了，评估或者 cargo 还在")
    finally:
        worker.kill()


def test_an_evaluation_past_its_limit_is_killed_with_everything_it_started(monkeypatch, tmp_path):
    pidfile = tmp_path / "pid"
    script = tmp_path / "python"  # 冒充解释器：拉起一个孙进程，然后不回来
    script.write_text(f"#!/bin/sh\nsleep 60 &\necho $! > {pidfile}\nwait\n")
    script.chmod(0o755)
    monkeypatch.setattr(evaluator.sys, "executable", str(script))
    got = evaluator.run_isolated("x.rs", {}, [1], "e", timeout_s=3)
    assert got == {"failure": "timeout", "reason": "评估超过 3 秒，被停掉了"}
    time.sleep(0.2)
    with pytest.raises(ProcessLookupError):
        os.kill(int(pidfile.read_text()), 0)


def test_environment_trouble_is_logged_but_not_shown_to_the_model(monkeypatch, caplog):
    pytest.importorskip("openevolve", reason="需要 uv sync --group evolve")
    monkeypatch.setattr(evaluator, "run_isolated", lambda *a: {"failure": "env", "reason": "连不上 db.internal"})  # fmt: skip
    got = evaluator.evaluate("x.rs", {}, [1], "e", 1)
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

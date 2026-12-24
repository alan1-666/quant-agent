"""真的让 OpenEvolve 跑起来：模型是本机假服务，编译、沙箱和回测程序都是真的，行情是现造的。"""

import importlib.util
import json
import os
import re
import shutil
import signal
import subprocess
import threading
import time
from dataclasses import replace
from decimal import Decimal

import numpy as np
import pytest

from research.data import colfile
from research.evolve import evaluator
from research.evolve.run import strip_tests
from research.evolve.settings import system_prompt
from research.gates import evaluate as grading
from research.mcp_server.server import REPO, Config
from research.registry import build, store
from tests.evolve.conftest import KEY, PYTHON, alive, edit, ok, until

pytestmark = [
    pytest.mark.skipif(importlib.util.find_spec("openevolve") is None, reason="需要 uv sync --group evolve"),
    pytest.mark.skipif(not (REPO / "build/release/apps/backtest/backtest").exists() or shutil.which("cargo") is None,
                       reason="需要编好的回测程序和 Rust 工具链"),
]  # fmt: skip

KINDS = ["good", "compile", "trap", "fuel", "source_check", "outside", "junk"]
PRICE_IN, PRICE_OUT = Decimal("3"), Decimal("15")


class Loop:
    """一次 python -m research.evolve run。"""

    def __init__(self, tmp, model, db):
        self.tmp, self.model, self.db, self.dir = tmp, model, db, tmp / "evolve/t"
        self.proc = None

    def start(self, iterations: int, workers: int = 2, python=PYTHON) -> subprocess.Popen:
        config = self.tmp / "config.toml"
        config.write_text(
            f'run = "t"\nseed = "strategies/seed/src/lib.rs"\niterations = {iterations}\nworkers = {workers}\n'
            f'islands = 2\neval_timeout_s = 960\n[[models]]\nname = "fake"\nweight = 1\ntemperature = 0.5\nmax_tokens = 2000\n'
            f"input_usd_per_mtok = {PRICE_IN}\noutput_usd_per_mtok = {PRICE_OUT}\n"
        )
        env = os.environ | {"QUANT_LLM_BASE_URL": self.model.url, "QUANT_LLM_API_KEY": KEY}
        self.log = open(self.tmp / "log.txt", "a")
        self.proc = subprocess.Popen([*python, "run", "--config", config], cwd=REPO, env=env,
                                     stdout=self.log, stderr=self.log, start_new_session=True)  # fmt: skip
        return self.proc

    def text(self) -> str:
        return (self.tmp / "log.txt").read_text()

    def rows(self, sql: str, *args) -> list[dict]:
        with store.connect(self.db) as c:
            return c.execute(sql, args).fetchall()

    def rows_exec(self, sql: str) -> None:
        with store.connect(self.db) as c:
            c.execute(sql)

    def state(self) -> dict:
        return self.rows("select * from evolve_run")[0]

    def until(self, what, seconds: float = 90) -> None:
        end = time.monotonic() + seconds
        while not what():
            assert time.monotonic() < end, f"等不到。日志末尾：\n{self.text()[-3000:]}"
            assert self.proc.poll() is None, f"进程没了。日志末尾：\n{self.text()[-3000:]}"
            time.sleep(0.2)


@pytest.fixture
def loop(world, model, db):
    it = Loop(world, model, db)
    yield it
    if it.proc and it.proc.poll() is None:
        os.killpg(it.proc.pid, signal.SIGKILL)
        it.proc.wait()


def test_a_run_survives_every_kind_of_bad_answer(loop, model, db):
    # 登记库里已经有种子的锁箱结果。它一个字都不能出现在发给模型的内容里
    secret = 7.654321
    with store.connect(db) as c:
        seed = store.submit(c, strip_tests((REPO / "strategies/seed/src/lib.rs").read_text()))["id"]
        for sql in (
            "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, 3, 'x', true, %s)",
            "insert into lockbox_opening (source_sha256, candidate_id, result, daily, end_ns) values ('x', %s, %s, '{}', 0)",
        ):
            c.execute(sql, (seed, json.dumps({"lockbox": {"sharpe": secret}})))

    kinds = KINDS * 2
    model.answer = lambda n, req: ok(edit(req, kinds[n - 1], 100 + n), 1000 + n, 100 + n)
    assert loop.start(len(kinds)).wait(300) == 0, loop.text()[-3000:]
    assert loop.state()["state"] == "finished" and loop.state()["iteration"] == len(kinds)

    # 每次调用一条费用，用量和金额都对得上
    assert len(model.requests) == len(kinds)
    usage = loop.rows("select * from llm_usage order by prompt_tokens")
    assert [(u["prompt_tokens"], u["output_tokens"]) for u in usage] == [(1001 + i, 101 + i) for i in range(len(kinds))]  # fmt: skip
    assert all(u["cost_usd"] == (u["prompt_tokens"] * PRICE_IN + u["output_tokens"] * PRICE_OUT) / 1_000_000 for u in usage)  # fmt: skip
    assert {(u["source"], u["run_id"], u["model"]) for u in usage} == {("openevolve", "t", "fake")}
    assert loop.rows("select * from evolve_llm_call") == []

    # 除了没给出改动的和只改了框外的，每个候选都在库里，失败类别和报错原文都对
    rows = loop.rows(
        "select c.id, c.source, c.origin, e.* from candidate c join evolve_eval e on e.candidate_id = c.id where c.id <> %s", seed)  # fmt: skip
    by_n = {int(re.search(r"LOOKBACK: usize = (\d+)", r["source"])[1]): r for r in rows}
    expected = {101 + i: k for i, k in enumerate(kinds) if k not in ("outside", "junk")}
    assert {n: r["failure"] or "good" for n, r in by_n.items()} == expected
    words = {"compile": "mismatched types", "trap": "index out of bounds", "fuel": "all fuel consumed", "source_check": "include_str"}  # fmt: skip
    ids = {r["id"] for r in rows} | {seed}
    for n, r in by_n.items():
        assert expected[n] == "good" or (r["score"] == 0 and words[expected[n]] in r["reason"])
        o = r["origin"]
        assert (
            o["model"] == "fake" and o["generation"] >= 1 and o["parent"] in ids and o["run"] == "t"
        )
        assert o["prompt_version"] == loop.state()["prompt_version"]
        assert Decimal(o["cost_usd"]) == Decimal((n + 900) * 3 + n * 15) / 1_000_000

    # 分数和拿同一份源码单独打分的一样
    cfg = Config.from_env()
    with store.connect(db) as c:
        for r in rows + loop.rows("select * from evolve_eval join candidate on id = candidate_id where id = %s", seed):  # fmt: skip
            alone = grading.evaluate(cfg, c, r["source"])
            assert (r["score"], r["raw"]) == (alone.score, alone.raw)
            assert r["raw"] is None or r["detail"] == {**alone.detail}

    # OpenEvolve 收到的反馈里带着报错原文
    trace = [json.loads(x) for x in (loop.dir / "trace.jsonl").read_text().splitlines()]
    errors = " ".join(t["artifacts"].get("error", "") for t in trace)
    assert len(trace) == len(expected) and all(w in errors for w in words.values())
    # 没给出改动的和只改了框外的也有记录
    assert len((loop.dir / "trace_failures.jsonl").read_text().splitlines()) == 4

    sent = json.dumps(model.requests, ensure_ascii=False)
    assert str(secret) not in sent and "锁箱" not in sent
    assert str(REPO) not in sent and str(loop.tmp) not in sent
    assert model.requests[0]["messages"][0]["content"] == system_prompt()

    # Key 只出现在发给接口的请求头里
    assert set(model.keys) == {f"Bearer {KEY}"}
    written = [p for p in loop.tmp.rglob("*") if p.is_file()]
    assert len(written) > 10 and not any(KEY.encode() in p.read_bytes() for p in written)
    assert (next(loop.dir.glob("starts/*")) / "system.md").read_text() == system_prompt()


def test_over_budget_it_waits_without_losing_or_spinning(loop, model):
    model.answer = lambda n, req: ok(edit(req, "good", 100 + n))  # 每次 0.0045 美元
    loop.rows_exec("update llm_budget set daily_usd = 0.01")
    loop.start(6, workers=1)
    loop.until(lambda: loop.rows("select 1 from evolve_run where state = 'paused_budget'"))
    assert len(model.requests) == 3 and "今天已花 0.013500 美元" in loop.state()["reason"]
    since = loop.state()["state_since"]
    time.sleep(12)  # 够它再看两次账
    assert len(model.requests) == 3
    shown = subprocess.run([*PYTHON, "status"], cwd=REPO, capture_output=True, text=True).stdout
    assert "预算暂停中" in shown and loop.state()["state_since"] == since

    # 停在预算上的时候也能干净退出，再启动还是停在这里，不会借重启多花钱
    loop.proc.send_signal(signal.SIGTERM)
    assert loop.proc.wait(30) == 0 and loop.state()["state"] == "stopped"
    loop.start(6, workers=1)
    loop.until(lambda: loop.state()["state"] == "paused_budget")
    assert len(model.requests) == 3

    loop.rows_exec("update llm_usage set created = created - interval '1 day'")  # 到了第二天
    assert loop.proc.wait(120) == 0
    assert len(model.requests) == 6
    # 停住的那一次没有丢：六次都有候选，加上种子
    assert loop.rows("select count(*) as n from candidate")[0]["n"] == 7


def descendants(pid: int) -> set[int]:
    table = [x.split() for x in subprocess.check_output(["ps", "-axo", "pid=,ppid="], text=True).splitlines()]  # fmt: skip
    found, grew = {pid}, True
    while grew:
        more = {int(p) for p, parent in table if int(parent) in found} - found
        found, grew = found | more, bool(more)
    return found - {pid}


def test_killed_or_stopped_it_picks_up_where_it_was(loop, model):
    stuck, release = threading.Event(), threading.Event()

    def answer(n, req):
        if n == 4:
            stuck.set()
            release.wait(60)
        return ok(edit(req, "good", 100 + n))

    model.answer = answer
    loop.start(9, workers=1)
    assert stuck.wait(120), loop.text()[-3000:]
    # 强杀，第四次调用正在等回复。工作进程要自己跟着退
    children = descendants(loop.proc.pid)
    loop.proc.kill()
    loop.proc.wait()
    release.set()
    until(lambda: not any(alive(p) for p in children), "主进程没了，工作进程还在")
    assert loop.rows("select count(*) as n from llm_usage")[0]["n"] == 3
    assert loop.rows("select count(*) as n from evolve_llm_call")[0]["n"] == 1

    # 重启：那次说不清的按上限入账，然后从第 4 次接着跑
    loop.start(9, workers=1)
    loop.until(lambda: len(model.requests) >= 6)
    loop.proc.send_signal(signal.SIGTERM)
    assert loop.proc.wait(60) == 0
    assert loop.state()["state"] == "stopped"
    assert "Resuming from checkpoint at iteration 4" in loop.text()
    most = loop.rows("select * from llm_usage where output_tokens = 2000")
    assert len(most) == 1 and most[0]["prompt_tokens"] > 5000 and most[0]["cost_usd"] > Decimal("0.03")  # fmt: skip

    before = {r["id"] for r in loop.rows("select id from candidate")}
    assert loop.start(9, workers=1).wait(120) == 0, loop.text()[-3000:]
    assert loop.state()["state"] == "finished" and loop.state()["iteration"] == 9
    assert before < {r["id"] for r in loop.rows("select id from candidate")}
    # 发出去的每一次都有一条费用，一条不多
    assert loop.rows("select count(*) as n from llm_usage")[0]["n"] == len(model.requests)
    assert loop.rows("select * from evolve_llm_call") == []

    # 已经跑完的再启动，什么都不做
    sent = len(model.requests)
    assert loop.start(9).wait(60) == 0 and len(model.requests) == sent
    # 打分环境变了，旧种群的分数不能再用
    refdata = loop.tmp / "refdata.json"
    refdata.write_text(refdata.read_text().replace('"taker_fee": "0.0005"', '"taker_fee": "0.0006"'))  # fmt: skip
    assert loop.start(12).wait(60) == 1 and "不能比" in loop.text() and len(model.requests) == sent


def all_done(loop, n: int) -> None:
    """n 次都真的做完了：种群收下 n 个不同的候选，都在库里；发出去的每个请求一条费用。

    库里可能多出一两个：停下的那一刻刚算完、种群还没收下的，那一次会重做。
    """
    s = loop.state()
    assert (s["state"], s["iteration"]) == ("finished", n), s["reason"]
    trace = [json.loads(x) for x in (loop.dir / "trace.jsonl").read_text().splitlines()]
    taken = {int(t["child_metrics"]["candidate"]) for t in trace}
    assert len(trace) == len(taken) == n
    assert taken < {r["id"] for r in loop.rows("select id from candidate")}
    assert loop.rows("select count(*) as n from llm_usage")[0]["n"] == len(loop.model.requests)


@pytest.mark.parametrize("how", ["内存不够，杀掉一个工作进程", "停止信号发给整个进程组"])
def test_losing_a_worker_does_not_end_the_search(loop, model, how):
    """进程池坏了以后 OpenEvolve 会存一份编号等于总次数的档，不能当成全做完了。"""
    gate = threading.Event()

    def answer(n, req):
        if n >= 5:
            gate.wait(60)
        return ok(edit(req, "good", 100 + n))

    model.answer = answer
    loop.start(10, workers=2)
    loop.until(lambda: len(model.requests) >= 5)
    if "内存" in how:
        table = subprocess.check_output(
            ["ps", "-axwwo", "pid=,ppid=,command="], text=True
        )  # ww：Linux 上不加会截成 80 列
        ours = [x.split() for x in table.splitlines() if "spawn_main" in x]
        os.kill(next(int(x[0]) for x in ours if x[1] == str(loop.proc.pid)), signal.SIGKILL)
        code, state = 1, "failed"
    else:
        os.killpg(loop.proc.pid, signal.SIGTERM)  # systemctl stop 默认就是这样发的
        code, state = 0, "stopped"
    gate.set()
    assert loop.proc.wait(90) == code, loop.text()[-3000:]
    s = loop.state()
    assert s["state"] == state and s["iteration"] < 10 and ("工作进程" in s["reason"]) == bool(code)

    assert loop.start(10, workers=2).wait(200) == 0, loop.text()[-3000:]
    all_done(loop, 10)


def test_an_unfinished_early_one_is_not_skipped(loop, model, monkeypatch):
    """第 1 次还在等模型时别的都做完并存了档。停下再启动，少的那次要补上。

    同时模仿研究机上的定时任务：把用不到的那个场所的数据重写一遍，搜索不该受影响。
    """
    col = loop.tmp / "col"
    shutil.copytree(os.environ["QUANT_DATA_DIR"], col)
    monkeypatch.setenv("QUANT_DATA_DIR", str(col))
    go = threading.Event()

    def answer(n, req):
        if n == 1:
            go.wait(60)
        if n == 3:
            colfile.write_dataset(col / "uniswap_v3_arb/WETHUSDC_500/bars", {"open_time_ns": np.zeros(1, "<i8")})  # fmt: skip
        return ok(edit(req, "good", 100 + n))

    model.answer = answer
    loop.start(8, workers=2)
    loop.until(lambda: len(model.requests) >= 6)
    loop.proc.send_signal(signal.SIGTERM)
    threading.Timer(1, go.set).start()
    assert loop.proc.wait(90) == 0 and loop.state()["state"] == "stopped"
    assert loop.start(8, workers=2).wait(200) == 0, loop.text()[-3000:]
    all_done(loop, 8)


def test_a_broken_evaluation_is_done_again(loop, model):
    """第 3 次评估时品种信息读不出来。这不是策略的 0 分：不进种群，重新启动时补做。"""
    refdata = loop.tmp / "refdata.json"
    good = refdata.read_text()

    def answer(n, req):
        refdata.write_text("{" if n == 3 else good)
        return ok(edit(req, "good", 100 + n))

    model.answer = answer
    assert loop.start(5, workers=1).wait(200) == 1
    s = loop.state()
    assert (s["state"], s["iteration"]) == ("failed", 4) and "评估环境出错" in s["reason"]
    assert loop.start(5, workers=1).wait(200) == 0, loop.text()[-3000:]
    all_done(loop, 5)


def test_a_stop_while_the_workers_start_is_still_a_stop(loop, model):
    """OpenEvolve 起工作进程之前会装上自己的信号处理。正好那一刻来的信号，也要认得是被叫停。"""
    code = (
        "import os, signal, sys\n"
        "from openevolve.process_parallel import ProcessParallelController as P\n"
        "from research.evolve.__main__ import main\n"
        "start = P.start\n"
        "P.start = lambda self: (os.kill(os.getpid(), signal.SIGTERM), start(self))\n"
        "sys.exit(main())\n"
    )
    assert loop.start(9, python=[PYTHON[0], "-c", code]).wait(90) == 0, loop.text()[-3000:]
    assert "Received signal" in loop.text()  # 真的是 OpenEvolve 的处理函数接到的
    assert (loop.state()["state"], loop.state()["reason"]) == ("stopped", "")


def test_a_wrong_key_stops_the_run(loop, model):
    model.answer = lambda n, req: (401, {}, {"error": {"message": f"Incorrect API key: {KEY}"}})
    assert loop.start(100).wait(120) == 1
    assert loop.state()["state"] == "failed" and "连续拒绝" in loop.state()["reason"]
    assert len(model.requests) < 10 and KEY not in loop.text() + loop.state()["reason"]
    assert loop.rows("select * from llm_usage") == []
    assert loop.state()["iteration"] == 0  # 被拒绝的不算做完，换对 Key 以后一次不少


def test_a_score_does_not_depend_on_the_lockbox(world, db, market, tmp_path, monkeypatch):
    """同一份行情，把锁箱那段整个切掉，分数、明细一个数都不变。"""
    cfg = Config.from_env()
    source = strip_tests((REPO / "strategies/seed/src/lib.rs").read_text())
    shutil.copytree(market / "col", tmp_path / "col")
    bars = tmp_path / "col/binance_um/BTCUSDT/bars"
    cols = colfile.read_dataset(bars)
    before = cols["open_time_ns"] < np.datetime64(cfg.lockbox_start, "ns").astype("int64")
    assert 0 < before.sum() < len(before)
    colfile.write_dataset(bars, {k: v[before] for k, v in cols.items()})
    with store.connect(db) as c:
        whole = evaluator.grade(cfg, c, source, {}, "整份")
        cut = evaluator.grade(replace(cfg, data_dir=tmp_path / "col"), c, source, {}, "切掉")
        assert whole["failure"] is None and whole == cut
        assert (
            c.execute("select count(*) as n from evolve_eval").fetchone()["n"] == 2
        )  # 真的算了两次


def test_the_build_directory_does_not_change_the_module(tmp_path, monkeypatch):
    """每个 worker 一个编译目录，编出来的字节还是一样的。"""
    source = strip_tests((REPO / "strategies/seed/src/lib.rs").read_text())
    out = []
    for name in ("a", "b"):
        monkeypatch.setattr(build, "ROOT", tmp_path / name)
        out.append(build.build(source).wasm)
    assert out[0] and out[0] == out[1]

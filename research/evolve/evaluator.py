"""OpenEvolve 的评估函数。OpenEvolve 按路径加载这个文件，调里面的 evaluate。

真正的活在单独的子进程里干：编译和回测都会再拉起别的程序，到时间要能连它们一起杀掉；
策略把评估弄崩了，也只崩这一个子进程。任何失败都变成 0 分加原文，不往外抛。
"""

import hashlib
import json
import logging
import math
import multiprocessing
import os
import re
import signal
import subprocess
import sys
import threading
import time
from dataclasses import replace
from datetime import date
from pathlib import Path

import numpy as np

from research.gates import evaluate as grading
from research.gates import gates
from research.mcp_server.server import DAY_NS, REPO, Config
from research.registry import build as builder
from research.registry import store

log = logging.getLogger(__name__)

SLOTS = REPO / "target/evolve"  # 每个同时在跑的评估一个编译目录
# 编译和回测（mcp_server 里写死 600 秒）各有时限，先到的话结果会入库。总时限只兜底，
# 比它们加起来短就会抢先，结果没记下来，同样的源码下次还要再跑一遍
MIN_TIMEOUT_S = builder.TIMEOUT_S + 600 + 30
METRICS = ("sharpe", "lower_quartile", "turnover_penalty", "params", "total_return", "max_drawdown", "fills")  # fmt: skip


def instruments(seed: str) -> list[int]:
    """种子交易哪几个品种。只认可改区域外面写的：那里模型改不了，所以整个搜索用的都是这几个。"""
    shell = re.sub(r"// EVOLVE-BLOCK-START.*?// EVOLVE-BLOCK-END", "", seed, flags=re.S)
    ids = dict(re.findall(r"^const (\w+): InstrumentId = (\d+);", shell, re.M))
    used = re.findall(r"^\s*instruments: vec!\[([\w, ]+)\]", shell, re.M)
    names = [n.strip() for n in used[0].split(",") if n.strip()] if len(used) == 1 else []
    if not names or not set(names) <= set(ids):
        raise ValueError(
            "认不出种子交易哪几个品种。编号写成 `const 名字: InstrumentId = 编号;`，spec 里写 `instruments: vec![名字]`，"
            "都要在 EVOLVE-BLOCK 外面"
        )
    return sorted({int(ids[n]) for n in names})


def env_sha256(cfg: Config, ids: list[int]) -> str:
    """引擎、数据、打分规则和编译环境的指纹。它不变，两个分数才能比。

    数据只算打分真的会读的：这几个品种、锁箱之前。研究机上有定时任务天天往数据目录里追加行情，
    整个目录都算进来的话，一次搜索活不过半天。比的是内容，不是修改时间：定时任务每次都整份重写。
    """
    nothing = Path("/nonexistent")
    # 晋级门的指纹里有回测程序、规则和锁箱日期，这部分照用；行情和品种信息换成下面自己算的
    rest = gates.fingerprint(replace(cfg, data_dir=nothing, refdata=nothing))
    h = hashlib.sha256(f"{rest}{builder.fingerprint()}".encode())
    listed = {i["id"]: i for i in json.loads(cfg.refdata.read_text())["instruments"]}
    end = (cfg.lockbox_start - date(1970, 1, 1)).days * DAY_NS
    for i in ids:
        if i not in listed:
            raise ValueError(f"品种信息里没有编号 {i}")
        h.update(json.dumps(listed[i], sort_keys=True).encode())
        if listed[i].get(
            "market"
        ):  # 股票合约的分红、拆股也进打分。锁箱以后的不算，不然多公布一次分红就变
            actions = json.loads(cfg.refdata.with_name("corp_actions.json").read_text())["actions"]
            mine = [a for a in actions if (a["venue"], a["symbol"]) == (listed[i]["venue"], listed[i]["symbol"]) and a["effective_ns"] <= end]  # fmt: skip
            h.update(json.dumps(mine, sort_keys=True).encode())
        root = cfg.data_dir / listed[i]["venue"] / listed[i]["symbol"]
        found = sorted(root.glob("*/meta.json"))
        if not found:
            raise ValueError(f"{listed[i]['symbol']} 没有行情数据")
        for meta in found:
            columns = [c["name"] for c in json.loads(meta.read_text())["columns"]]
            h.update(f"{meta.parent.name} {columns}".encode())
            # 第一列是时间，从早到晚。正好在锁箱零点结算的资金费算训练段的，所以含这一刻
            times = np.fromfile(meta.with_name(f"{columns[0]}.bin"), "<i8")
            rows = int(np.searchsorted(times, end, side="right"))
            for c in columns:
                h.update(np.fromfile(meta.with_name(f"{c}.bin"), "<i8", count=rows))
    return h.hexdigest()


def grade(cfg: Config, conn, source: str, origin: dict, env: str) -> dict:
    """入库、编译、打分，结果存进 evolve_eval。同样的源码在同样的环境下只编一次、只跑一次。
    策略自己的问题写在 failure 和 reason 里；环境的问题照常抛。"""
    started = time.monotonic()
    if "\0" in source:  # Postgres 的 text 存不了
        return {"failure": "source_check", "reason": "源码里有空字符（U+0000）"}
    # 两个 worker 同时拿到一样的源码时，后来的等着用现成的。连接断开就放锁
    conn.execute("select pg_advisory_lock(hashtextextended(%s, 0))", (source,))
    cand = store.submit(conn, source, origin, build=cfg.build)
    find = "select candidate_id, score, raw, failure, reason, detail from evolve_eval where candidate_id = %s and env_sha256 = %s"
    if row := conn.execute(find, (cand["id"], env)).fetchone():
        return row
    try:
        got = grading.evaluate(cfg, conn, source, origin)
    except subprocess.TimeoutExpired as e:
        got, failure = grading.Evaluation(0.0, reason=f"回测超过 {e.timeout:.0f} 秒"), "timeout"
    else:
        if got.raw is not None and not math.isfinite(got.raw):
            got = grading.Evaluation(0.0, reason=f"算出来的分数是 {got.raw}")
        if cand["status"] == "rejected":
            failure = cand["reject_kind"]
        elif got.raw is not None:
            failure = None
        elif got.reason.startswith("回测失败："):  # 回测程序对策略出错的统一开头
            failure = "fuel" if "all fuel consumed" in got.reason else "trap"
        else:
            failure = "no_score"
    conn.execute(
        "insert into evolve_eval (candidate_id, env_sha256, score, raw, failure, reason, detail, ms) "
        "values (%s, %s, %s, %s, %s, %s, %s, %s) on conflict do nothing",
        (cand["id"], env, got.score, got.raw, failure, got.reason.replace("\0", ""), json.dumps(got.detail),
         int((time.monotonic() - started) * 1000)),
    )  # fmt: skip
    return conn.execute(find, (cand["id"], env)).fetchone()


def run_isolated(path: str, origin: dict, ids: list[int], env: str, timeout_s: float) -> dict:
    """在子进程里跑 grade。超时返回 failure=timeout，环境出错返回 failure=env，都不入库。"""
    args = json.dumps(
        {"path": path, "origin": origin, "ids": ids, "env": env, "parent": os.getpid()}
    )
    proc = subprocess.Popen(
        [sys.executable, "-m", "research.evolve.evaluator", args], cwd=REPO,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True,
    )  # fmt: skip
    try:
        out, err = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        return {"failure": "timeout", "reason": f"评估超过 {timeout_s:.0f} 秒，被停掉了"}
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.communicate()
    if proc.returncode != 0:
        return {"failure": "env", "reason": err.strip()[-2000:] or f"退出码 {proc.returncode}"}
    return json.loads(out)


def evaluate(program_path: str, origin: dict, ids: list[int], env: str, timeout_s: float):
    """OpenEvolve 调的入口。返回的内容会原样进提示词，所以只有训练段的数字和这份源码自己的报错。"""
    from openevolve.evaluation_result import EvaluationResult

    try:
        got = run_isolated(program_path, origin, ids, env, timeout_s)
    except Exception as e:  # 连子进程都起不来
        got = {"failure": "env", "reason": repr(e)}
    who = {"candidate": str(got["candidate_id"])} if "candidate_id" in got else {}
    if got["failure"] is None:
        detail = got["detail"]
        metrics = {"combined_score": got["score"], "raw_score": got["raw"], **{k: detail[k] for k in METRICS}}  # fmt: skip
        folds = "训练段平均切成几段，各段的夏普：" + "、".join(f"{x:.2f}" for x in detail["folds"])
        return EvaluationResult(metrics=metrics | who, artifacts={"folds": folds})
    reason = got["reason"]
    if got["failure"] == "env":
        # 原文里可能有本机路径和库的地址，只进日志，不给模型看
        log.error("评估环境出错：%s", reason)
        reason = "评估程序自己出了错，和这份源码无关"
    return EvaluationResult(
        metrics={"combined_score": 0.0, "failure": got["failure"]} | who,
        artifacts={"error": reason},
    )


def _take_slot() -> Path:
    """占一个没人用的编译目录，占到进程退出为止。"""
    import fcntl

    global _slot_lock  # 文件对象被回收，锁就没了
    n = 0
    while True:
        slot = SLOTS / str(n)
        slot.mkdir(parents=True, exist_ok=True)
        _slot_lock = open(slot / "slot.lock", "w")
        try:
            fcntl.flock(_slot_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return slot
        except BlockingIOError:
            _slot_lock.close()
            n += 1


def _die_with(parent: int) -> None:
    """拉起我的进程没了（被强杀也算），就连同自己拉起的编译和回测一起退出。"""
    while os.getppid() == parent:
        time.sleep(1)
    os.killpg(0, signal.SIGKILL)


def main() -> None:
    args = json.loads(sys.argv[1])
    threading.Thread(target=_die_with, args=(args["parent"],), daemon=True).start()
    cfg = Config.from_env()
    if env_sha256(cfg, args["ids"]) != args["env"]:
        raise SystemExit("循环开始以后，引擎、数据、规则或编译环境变过，新旧分数不能比")
    builder.ROOT = _take_slot()  # 编译目录是模块里的全局量；这个进程只编这一份，改它不影响别人
    source = Path(args["path"]).read_bytes().decode()  # 按字节读，换行原样，哈希才对得上
    with store.connect(cfg.database_url) as conn:
        print(json.dumps(grade(cfg, conn, source, args["origin"], args["env"])))


def _exit_after_parent() -> None:
    multiprocessing.parent_process().join()
    os._exit(1)


if __name__ == "__main__":
    main()
elif __name__ == "evaluation_module" and multiprocessing.parent_process() is not None:
    # OpenEvolve 的工作进程。主进程被强杀时它们不会自己退，会一直占着内存
    threading.Thread(target=_exit_after_parent, daemon=True).start()

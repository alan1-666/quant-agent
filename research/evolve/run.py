"""拉起 OpenEvolve，看着它跑，记下它的状态。

OpenEvolve 0.4.1 一行没改，只用它自己的配置项、两个公开的挂钩（island_selector、population_strategy）
和它写的运行记录。
"""

import asyncio
import fcntl
import json
import logging
import multiprocessing
import os
import re
import shutil
import signal
import sys
import threading
import time
from datetime import UTC, datetime
from pathlib import Path

import psycopg

from research.evolve import evaluator
from research.evolve.proxy import Meter, Proxy
from research.evolve.settings import HERE, Settings, system_prompt, version
from research.mcp_server.server import REPO, Config
from research.registry import store

log = logging.getLogger(__name__)

FOREVER_S = 30 * 86_400  # 转发会扣住请求等预算，OpenEvolve 这边不能先超时
KEEP_CHECKPOINTS = 3
MAX_ENV_ERRORS = 5


def init_schema(conn) -> None:
    store.init_schema(conn)
    for f in (REPO / "research/ledger/schema.sql", HERE / "schema.sql"):
        conn.execute(f.read_text())


def upstream() -> tuple[str, str]:
    """接口地址和 Key。读完就从环境里拿掉，后面拉起的工作进程、编译和回测都看不到。"""
    try:
        return os.environ.pop("QUANT_LLM_BASE_URL"), os.environ.pop("QUANT_LLM_API_KEY")
    except KeyError as e:
        raise ValueError(f"没有设置环境变量 {e.args[0]}") from None


def strip_tests(source: str) -> str:
    """去掉末尾的单测：不影响编出来的策略，却占了种子一大半的篇幅，每次调用都要付钱。"""
    return re.sub(r"\n#\[cfg\(test\)\]\nmod tests \{.*\Z", "", source, flags=re.S)


def checkpoints(run_dir: Path) -> list[Path]:
    """存完整了的存档，新的在前。best_program_info.json 是最后写的，它完好就说明整份都写完了。

    编号大的不一定新：几个 worker 并行，第 8 次可能比第 7 次先做完。所以按写完的时间排。
    """
    done = []
    for info in run_dir.glob("checkpoints/checkpoint_*/best_program_info.json"):
        try:
            json.loads(info.read_text())
        except ValueError:
            continue  # 写到一半被强杀
        done.append(info)
    return [f.parent for f in sorted(done, key=lambda f: f.stat().st_mtime_ns, reverse=True)]


def prune(run_dir: Path, keep: int) -> None:
    """每做完一个就存一份完整的种群，不清理的话几千次以后有几十 GB。"""
    kept = checkpoints(run_dir)[:keep]
    for d in run_dir.glob("checkpoints/checkpoint_*"):
        if d not in kept:
            shutil.rmtree(d)


class Progress:
    """真正做完了几次，从 OpenEvolve 的两份运行记录里数：每做完一次，它往其中一份写一行。

    不能看存档的编号。几个 worker 并行时，第 5 次可能先于第 1 次做完；工作进程死掉的话，
    它还会直接存一份编号等于总次数的档，照编号续跑就会以为全做完了。
    """

    def __init__(self, run_dir: Path):
        self.done = self.made = 0  # 做完的；其中做出候选的
        self._read = {run_dir / name: 0 for name in ("trace.jsonl", "trace_failures.jsonl")}
        for path in self._read:
            with open(path, "ab+") as f:
                if f.tell():
                    f.seek(-1, os.SEEK_END)
                    if f.read(1) != b"\n":  # 上次写到一半被强杀，断掉那行不能和新的连在一起
                        f.write(b"\n")

    def update(self) -> int:
        for path, at in self._read.items():
            with open(path, "rb") as f:
                f.seek(at)
                for line in f:
                    self._read[path] += len(line)
                    try:
                        row = json.loads(line)
                    except ValueError:
                        continue
                    # 失败的那份里，有用量才说明模型给过回答、这一次用掉了。
                    # 没有的是工作进程死了、接口拒绝或者超时，要补做
                    self.made += "child_id" in row
                    self.done += "child_id" in row or bool(row.get("token_usage"))
        return self.done


def openevolve_config(s: Settings, proxy: Proxy, prompt: str, run_dir: Path, evaluator_args: dict) -> dict:  # fmt: skip
    return {
        "max_iterations": s.iterations,
        "checkpoint_interval": 1,  # 被强杀最多丢正在做的那几个
        "language": "rust",
        "file_suffix": ".rs",
        "random_seed": None,  # 设了的话重启以后会重复抽到同样的父代；模型本来就不可重现
        "enforce_evolve_blocks": True,
        "max_code_length": 20_000,
        "llm": {
            "api_base": proxy.url, "api_key": proxy.token,
            "timeout": FOREVER_S, "retries": 0, "retry_delay": 0,  # 等待和重试都在转发里做
            "models": [
                {"name": m["name"], "weight": float(m["weight"]), "temperature": float(m["temperature"]), "max_tokens": m["max_tokens"]}
                for m in s.models
            ],
        },
        "prompt": {"system_message": prompt, "suggest_simplification_after_chars": 6000},
        "database": {
            "num_islands": s.islands, "population_size": 200, "archive_size": 50, "random_seed": None,
            "log_prompts": False,  # 提示词和回复已经在 trace.jsonl 里，不用每份存档再抄一遍
            "artifacts_base_path": str(run_dir / "artifacts"),
            # 默认只带最早 100 个程序的报错，跑久了新候选的报错就到不了模型那里
            "max_snapshot_artifacts": None,
        },
        "evaluator": {
            "timeout": s.eval_timeout_s + 60,  # 真正的时限在 evaluator.py 里，这里只兜底
            "max_retries": 0, "cascade_evaluation": False, "parallel_evaluations": s.workers,
            "evaluator_args": evaluator_args,
        },
        "evolution_trace": {
            "enabled": True, "include_failures": True, "buffer_size": 1,
            "output_path": str(run_dir / "trace.jsonl"),
        },
    }  # fmt: skip


class Bookkeeper:
    """OpenEvolve 每收下一个候选就叫它一次：把模型、第几代、父代补进登记库，并留意评估环境是不是坏了。

    评估函数只拿得到源码，不知道这些，所以分两步写。
    """

    def __init__(self, database_url: str, run_id: str, prices: dict):
        self.database_url, self.run_id, self.prices = database_url, run_id, prices
        self.fatal = ""
        self._env_errors = 0
        self._todo: list[tuple] = []

    def admit(self, _snapshot, program, _island: int) -> bool:
        """评估环境出的错不是策略的 0 分：不收进种群，也不算做完，重新启动时补做。"""
        if program.metrics.get("failure") == "env":
            self._env_errors += 1
            if self._env_errors >= MAX_ENV_ERRORS:
                self.fatal = (
                    f"评估环境连续出错 {self._env_errors} 次，再跑只是白花模型的钱。原文在日志里"
                )
            return False
        self._env_errors = 0
        candidate, meta = program.metrics.get("candidate"), program.metadata
        if candidate:
            origin = {"generation": program.generation}
            if parent := (meta.get("parent_metrics") or {}).get("candidate"):
                origin["parent"] = int(parent)
            if model := meta.get("llm_model"):
                origin["model"] = model
            if used := meta.get("token_usage"):
                prompt = used["prompt_tokens"]
                # 和入账同一个算法
                output = max(used["completion_tokens"], used["total_tokens"] - prompt)
                cost = self.prices[model].cost(prompt, output)
                origin |= {"prompt_tokens": prompt, "output_tokens": output, "cost_usd": str(cost)}
            self._todo.append((json.dumps(origin), int(candidate), self.run_id))
            self.flush()
        return True

    def flush(self) -> None:
        """库一时连不上不能让循环停，留着下次写。同样的源码再次出现时不覆盖第一次的来历。"""
        try:
            with store.connect(self.database_url) as conn:
                while self._todo:
                    conn.execute(
                        "update candidate set origin = origin || %s::jsonb where id = %s and origin->>'run' = %s and not origin ? 'generation'",
                        self._todo[0],
                    )
                    self._todo.pop(0)
        except psycopg.OperationalError as e:
            log.error("候选的来历没写进库，下次再写：%s", e)


class Status:
    """evolve_run 里这次运行的那一行。"""

    def __init__(self, database_url: str, run_id: str):
        self.database_url, self.run_id = database_url, run_id
        self._last: tuple = ()
        self._at = 0.0

    def write(self, state: str, reason: str, iteration: int, must: bool = False) -> None:
        now = (state, reason, iteration)
        if now == self._last and time.monotonic() - self._at < 10:
            return
        try:
            with store.connect(self.database_url) as conn:
                conn.execute(
                    "update evolve_run set state_since = case when state = %s then state_since else now() end, "
                    "state = %s, reason = %s, iteration = greatest(iteration, %s), heartbeat = now() where run_id = %s",
                    (state, state, reason, iteration, self.run_id),
                )
        except psycopg.OperationalError as e:
            log.error("运行状态没写进库：%s", e)
            if must:
                raise
            return
        self._last, self._at = now, time.monotonic()


def start(s: Settings, conn, prompt: str, env: str, resuming: bool) -> bool:
    """登记这次运行。返回 False 表示它早就跑完了。"""
    row = conn.execute("select state, iterations, env_sha256 from evolve_run where run_id = %s", (s.run,)).fetchone()  # fmt: skip
    if row and row["state"] == "finished" and row["iterations"] >= s.iterations:
        return False
    if row and resuming and row["env_sha256"] != env:
        raise ValueError(
            f"上次跑 {s.run} 之后，引擎、数据、打分规则或编译环境变过，旧种群的分数和新的不能比。"
            "换一个 run 名字重开，seed 可以指到旧运行存档里的 best_program.rs"
        )
    conn.execute(
        "insert into evolve_run (run_id, state, iterations, prompt_version, env_sha256, config) values (%s, 'running', %s, %s, %s, %s) "
        "on conflict (run_id) do update set state = 'running', reason = '', state_since = now(), heartbeat = now(), "
        "iterations = excluded.iterations, prompt_version = excluded.prompt_version, env_sha256 = excluded.env_sha256, config = excluded.config",
        (s.run, s.iterations, version(prompt), env, json.dumps({"toml": s.text})),
    )
    return True


async def drive(s: Settings, evolve, proxy: Proxy, books: Bookkeeper, status: Status, progress: Progress, stopping, checkpoint, run_dir) -> str:  # fmt: skip
    """跑到做完、收到停止信号、或者出了再跑也没用的错。没跑满又不是被叫停的，返回原因。"""
    from openevolve.controller import EvolutionFailedError

    left, nothing = s.iterations - progress.update(), None
    if left <= 0 or stopping.is_set():
        return ""
    task = asyncio.create_task(evolve.run(iterations=left, checkpoint_path=str(checkpoint) if checkpoint else None))  # fmt: skip
    while not task.done():
        await asyncio.wait({task}, timeout=1)
        controller = evolve.parallel_controller
        if controller and (stopping.is_set() or proxy.meter.fatal or books.fatal):
            controller.request_shutdown()
        status.write(*proxy.meter.state(), progress.update())
        prune(run_dir, KEEP_CHECKPOINTS)
    try:
        await task
    except EvolutionFailedError as e:  # 这一趟一个候选都没做出来。可能只是剩的次数少，下面再判断
        nothing = e
    if stopping.is_set():
        return ""
    if progress.update() < s.iterations:
        return (
            f"只做完 {progress.done} 次就停了：工作进程被系统杀掉（多半是内存不够），或者有几次评估环境出错、"
            f"接口没给回答。原文在日志里，重新启动会补做。{nothing or ''}"
        )
    return "" if progress.made else f"{s.iterations} 次一个候选都没做出来。{nothing or ''}"


def run(s: Settings) -> int:
    """退出码 0：跑完了，或者按要求停了。1：出了错，原因在 evolve_run 和日志里，重新启动会接着跑。"""
    from openevolve import OpenEvolve
    from openevolve.config import Config as EvolveConfig
    from openevolve.population import PopulationStrategy

    base_url, key = upstream()
    cfg = Config.from_env()
    # 调本机的转发不能走系统代理，否则提示词和口令会发到代理那里
    for name in ("NO_PROXY", "no_proxy"):
        os.environ[name] = ",".join(filter(None, [os.environ.get(name), "127.0.0.1"]))
    # Linux 上默认是 fork：主进程里有转发的线程，fork 出来的子进程可能继承一把没人放的锁
    multiprocessing.set_start_method("spawn", force=True)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

    run_dir = cfg.runs_dir.with_name("evolve") / s.run  # 默认是 runs/evolve/<名字>
    run_dir.mkdir(parents=True, exist_ok=True)
    lock = open(run_dir / "lock", "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise ValueError(f"{s.run} 已经在跑了") from None

    checkpoint = next(iter(checkpoints(run_dir)), None)
    seed = run_dir / "seed.rs"
    if checkpoint is None:  # 续跑时用当初那份，配置里的种子后来改了也不算
        seed.write_text(strip_tests(s.seed.read_text()))
    ids = evaluator.instruments(seed.read_text())
    prompt, env = system_prompt(), evaluator.env_sha256(cfg, ids)
    with store.connect(cfg.database_url) as conn:
        init_schema(conn)
        if not start(s, conn, prompt, env, resuming=checkpoint is not None):
            print(f"{s.run} 已经跑完 {s.iterations} 次。要接着跑就调大 iterations")
            return 0
    prune(run_dir, 1)  # 清掉写了一半的存档，否则同一个编号再存时会和旧文件混在一起

    args = {
        "origin": {"via": "openevolve", "run": s.run, "prompt_version": version(prompt)},
        "ids": ids,
        "env": env,
        "timeout_s": s.eval_timeout_s,
    }
    status, progress = Status(cfg.database_url, s.run), Progress(run_dir)
    # 先确认种子能评出分来。评不出来说明编译或回测的环境没配好，不该开始花模型的钱
    try:
        first = evaluator.run_isolated(str(seed), **args)
    except SystemExit:
        status.write("stopped", "", 0, must=True)
        raise
    if first["failure"]:
        why = f"种子策略评不出分（{first['failure']}）：{first['reason']}"
        status.write("failed", why, 0, must=True)
        raise ValueError(why)

    stopping = threading.Event()

    def take_signals() -> None:
        for sig in (signal.SIGTERM, signal.SIGINT):
            signal.signal(sig, lambda *_: stopping.set())

    take_signals()
    meter = Meter(cfg.database_url, base_url, key, s.prices, "openevolve")
    meter.settle_leftovers(s.run)
    proxy = Proxy(meter, s.run)
    books = Bookkeeper(cfg.database_url, s.run, s.prices)

    def pick_island(ctx) -> int:
        """和默认一样轮流来。顺便把信号处理换回来：OpenEvolve 起工作进程之前会装上它自己的，那样分不清是
        被叫停还是跑完了。装好以后它马上就来问第一次派到哪个岛，这中间来过的信号从它的停止标记里看出来。"""
        take_signals()
        if evolve.parallel_controller.shutdown_event.is_set():
            stopping.set()
        return ctx.iteration % s.islands

    config = openevolve_config(s, proxy, prompt, run_dir, args)
    archive = run_dir / "starts" / datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
    archive.mkdir(parents=True, exist_ok=True)
    (archive / "config.toml").write_text(s.text)
    (archive / "system.md").write_text(prompt)
    shown = config | {"llm": {k: v for k, v in config["llm"].items() if k != "api_key"}}
    (archive / "openevolve.json").write_text(json.dumps(shown, ensure_ascii=False, indent=1))

    problem = ""
    try:
        evolve = OpenEvolve(
            str(seed), str(HERE / "evaluator.py"), EvolveConfig.from_dict(config), str(run_dir),
            island_selector=pick_island, population_strategy=PopulationStrategy(admit=books.admit),
        )  # fmt: skip
        problem = asyncio.run(
            drive(s, evolve, proxy, books, status, progress, stopping, checkpoint, run_dir)
        )
    except Exception as e:
        log.exception("循环出错")
        problem = repr(e)
    finally:
        proxy.close()
        books.flush()
    problem = meter.fatal or books.fatal or problem
    state = "failed" if problem else "stopped" if stopping.is_set() else "finished"
    status.write(state, problem, progress.update(), must=True)
    said = {"failed": "出错停下", "stopped": "按要求停下", "finished": "跑完了"}
    print(f"{s.run}：{said[state]} {problem}")
    return 1 if problem else 0

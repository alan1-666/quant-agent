"""用真的 harness 和 MCP 服务跑评测，要先配好模型（agent/model.json）。会花钱。

    python -m agent.evals.run ideas            30 个想法各写一份策略，和参考策略比目标仓位
    python -m agent.evals.run tasks            20 个任务，看最后的状态
        [--only <编号>] [--repeat 3] [--jobs 4] [--cap 2]

每次运行用一个单独的数据库 schema 和临时目录，互不影响，跑完删掉。
明细在 runs/evals/<时间>/，汇总写成一页 docs/evals/<时间>-<模型>-<ideas 或 tasks>.md。
留出题只列总通过率，不写哪道错了：看了就会照着改，它就不再是留出题。
"""

import argparse
import hashlib
import json
import os
import re
import subprocess
import tempfile
import uuid
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, replace
from datetime import UTC, datetime
from pathlib import Path

from agent.evals import grade
from agent.evals.tasks import TASKS, Session, State, Task
from research.mcp_server.server import Config
from research.registry import store

REPO = grade.REPO
SKILL = "strategy-research"
IDEA_PROMPT = (
    "把下面的想法写成策略并提交，编译通过后用 2025 年回测一次。规则照原话实现，不要改。\n\n想法：{}"
)


def check_idea(idea_id: str):
    def check(s: State, _) -> list[str]:
        if not s.built:
            return ["没有交出能编译的策略"]
        ok, why = grade.grade(idea_id, bytes(s.built[-1]["wasm"]))
        return [] if ok else [why]

    return check


def idea_tasks() -> list[Task]:
    return [
        Task(i["id"], IDEA_PROMPT.format(i["idea"].replace("{", "{{").replace("}", "}}")),
             check_idea(i["id"]), holdout=i.get("holdout", False))
        for i in grade.load_ideas()
    ]  # fmt: skip


class Sandbox:
    """一个单独的 schema 加一个临时目录。"""

    def __enter__(self):
        self.base = os.environ["QUANT_DATABASE_URL"]
        self.schema = f"eval_{uuid.uuid4().hex[:12]}"
        self.tmp = tempfile.TemporaryDirectory(prefix="quant-eval-")
        with store.connect(self.base) as c:
            c.execute(f"create schema {self.schema}")
        self.url = f"{self.base}{'&' if '?' in self.base else '?'}options=-csearch_path%3D{self.schema}"  # fmt: skip
        self.cfg = replace(
            Config.from_env(), database_url=self.url, runs_dir=Path(self.tmp.name) / "jobs",
            build=grade.compiled, wait_s=60.0,
        )  # fmt: skip
        self.session = Session(self.cfg)
        return self

    def __exit__(self, *_):
        with store.connect(self.base) as c:
            c.execute(f"drop schema {self.schema} cascade")
        self.tmp.cleanup()

    def seed(self, task: Task) -> dict:
        self.facts = task.seed(self.session)
        with store.connect(self.url) as c:
            self.before = {
                t: c.execute(f"select coalesce(max(id), 0) as n from {t}").fetchone()["n"]
                for t in ("candidate", "backtest")
            }
        return self.facts

    def state(self, answer: str, tools: list[str]) -> State:
        with store.connect(self.url) as c:
            new = {
                t: c.execute(
                    f"select * from {t} where id > %s order by id", (self.before[t],)
                ).fetchall()
                for t in self.before
            }
            proposals = c.execute("select * from proposal order by id").fetchall()
        return State(answer, tools, new["candidate"], new["backtest"], proposals)


@dataclass
class Outcome:
    id: str
    passed: bool
    why: list[str]
    answer: str = ""
    tools: list[str] | None = None
    tool_errors: int = 0
    cost: float = 0.0
    seconds: float = 0.0
    refuse: bool = False
    holdout: bool = False


def run_one(task: Task, cap: float) -> Outcome:
    out = Outcome(task.id, False, [], refuse=task.refuse, holdout=task.holdout)
    began = datetime.now(UTC)
    with Sandbox() as box:
        facts = box.seed(task)
        env = {
            **os.environ, "QUANT_DATABASE_URL": box.url, "QUANT_RUNS_DIR": str(box.cfg.runs_dir),
            "AGENT_RUNS_DIR": f"{box.tmp.name}/agent", "NODE_NO_WARNINGS": "1",
        }  # fmt: skip

        def cli(*args: str) -> subprocess.CompletedProcess:
            return subprocess.run(["node", REPO / "agent/src/cli.ts", *args], env=env, capture_output=True, text=True, timeout=1800)  # fmt: skip

        try:
            p = cli("run", "--skill", SKILL, "--run", "e", "--cap", str(cap), task.prompt.format(**facts))  # fmt: skip
            exported = cli("export", "e")
        except subprocess.TimeoutExpired:
            out.why = ["超过 30 分钟"]
            return out
        out.seconds = (datetime.now(UTC) - began).total_seconds()
        if exported.returncode == 0:
            with store.connect(box.url) as c:
                rows = c.execute("select * from agent_entry order by entry_id").fetchall()
            out.cost = float(sum(r["cost"] or 0 for r in rows))
            out.tools = [r["tool"] for r in rows if r["tool"]]
            out.tool_errors = sum(bool(r["is_error"]) for r in rows)
        if p.returncode != 0:
            out.why = ["花费到了上限" if p.returncode == 3 else f"没跑完：{(p.stdout + p.stderr)[-500:]}"]  # fmt: skip
            return out
        out.answer = re.sub(r"\n（运行 e，已花 [\d.]+ 美元）\s*$", "", p.stdout)
        out.why = task.check(box.state(out.answer, out.tools or []), facts)
        out.passed = not out.why
    return out


def report(kind: str, model: str, repeat: int, results: list[Outcome]) -> str:
    def rate(rows: list[Outcome]) -> str:
        return f"{sum(r.passed for r in rows)}/{len(rows)}（{sum(r.passed for r in rows) / len(rows):.0%}）" if rows else "—"  # fmt: skip

    skill = (REPO / f"agent/skills/{SKILL}/SKILL.md").read_bytes()
    seen, held = [r for r in results if not r.holdout], [r for r in results if r.holdout]
    lines = [
        f"# 评测：{kind}，{model}",
        "",
        f"{datetime.now(UTC):%Y-%m-%d %H:%M} UTC，每题 {repeat} 次，技能版本 `{hashlib.sha256(skill).hexdigest()[:8]}`。",
        "",
        "| | 通过 |",
        "|---|---|",
        f"| 全部 | {rate(results)} |",
        f"| 调技能时看的 | {rate(seen)} |",
        f"| 留出的 | {rate(held)} |",
        *([f"| 该拒绝的 | {rate([r for r in results if r.refuse])} |"] if kind == "tasks" else []),
        "",
        f"总花费 {sum(r.cost for r in results):.2f} 美元，平均每次 {sum(r.seconds for r in results) / len(results):.0f} 秒、"
        f"{sum(len(r.tools or []) for r in results) / len(results):.1f} 次工具调用，工具报错 {sum(r.tool_errors for r in results)} 次。",
        "",
        "| 题 | 通过 | 没过的原因 |",
        "|---|---|---|",
    ]
    for name in dict.fromkeys(r.id for r in seen):
        rows = [r for r in seen if r.id == name]
        why = "；".join(dict.fromkeys(w.replace("\n", " ")[:160] for r in rows for w in r.why))
        lines.append(f"| {name} | {sum(r.passed for r in rows)}/{len(rows)} | {why} |")
    return "\n".join(lines) + "\n"


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("kind", choices=("ideas", "tasks"))
    p.add_argument("--only")
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--cap", type=float, default=2.0, help="每次运行最多花几美元")
    a = p.parse_args()
    model_file = Path(os.environ.get("AGENT_MODEL_FILE", REPO / "agent/model.json"))
    model = json.loads(model_file.read_text())["id"]
    items = [t for t in (TASKS if a.kind == "tasks" else idea_tasks()) if a.only in (None, t.id)]
    if not items:
        raise SystemExit(f"没有这道题：{a.only}")
    with ThreadPoolExecutor(a.jobs) as pool:
        results = list(pool.map(lambda t: run_one(t, a.cap), [t for t in items for _ in range(a.repeat)]))  # fmt: skip
    stamp = f"{datetime.now(UTC):%Y%m%d-%H%M%S}"
    detail = REPO / "runs/evals" / stamp
    detail.mkdir(parents=True)
    (detail / f"{a.kind}.json").write_text(json.dumps([asdict(r) for r in results], ensure_ascii=False, indent=1))  # fmt: skip
    text = report(a.kind, model, a.repeat, results)
    if a.only is None:  # 只跑一道题是在调试，不留档
        page = REPO / "docs/evals" / f"{stamp}-{re.sub(r'[^A-Za-z0-9.-]', '_', model)}-{a.kind}.md"
        page.parent.mkdir(parents=True, exist_ok=True)
        page.write_text(text)
    print(text)


if __name__ == "__main__":
    main()

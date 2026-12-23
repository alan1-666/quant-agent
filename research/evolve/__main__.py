"""进化循环的命令行。

python -m research.evolve run    [--config 文件]    开始或接着跑。SIGTERM 干净退出，再启动从断的地方接着
python -m research.evolve status                    每次运行到哪了、为什么停着、今天花了多少
python -m research.evolve notes  [--config 文件]    给过了门 4 的候选写策略说明，跑完晋级门以后调

需要的环境变量：QUANT_DATABASE_URL；run 和 notes 还要 QUANT_LLM_BASE_URL、QUANT_LLM_API_KEY。
"""

import argparse
import sys
from datetime import timedelta
from pathlib import Path

from research.evolve import run as runner
from research.evolve.notes import write_notes
from research.evolve.proxy import Meter
from research.evolve.settings import HERE, load
from research.mcp_server.server import Config
from research.registry import store

STATES = {"running": "在跑", "paused_budget": "预算暂停中", "waiting_upstream": "等模型接口",
          "finished": "跑完了", "stopped": "按要求停下了", "failed": "出错停下了"}  # fmt: skip


def status() -> None:
    with store.connect(Config.from_env().database_url) as conn:
        runner.init_schema(conn)
        today = conn.execute("select spent_usd, daily_usd from llm_today").fetchone()
        print(f"今天（UTC）已花 {today['spent_usd']} 美元，上限 {today['daily_usd']}")
        for r in conn.execute("select *, now() - heartbeat as silent from evolve_run order by started desc").fetchall():  # fmt: skip
            said = f"{STATES[r['state']]}（从 {r['state_since']:%m-%d %H:%M} 起）{r['reason']}"
            if r["state"] in ("running", "paused_budget", "waiting_upstream") and r["silent"] > timedelta(minutes=2):  # fmt: skip
                said += f"\n    进程已经 {r['silent']} 没有动静，多半不在了，重新启动会接着跑"
            print(f"\n{r['run_id']}：做完 {r['iteration']} / {r['iterations']} 次，{said}")
            rows = conn.execute(
                "select coalesce(e.failure, '有分数') as kind, count(*) as n, max(e.raw) as best from evolve_eval e "
                "join candidate c on c.id = e.candidate_id where c.origin->>'run' = %s and e.env_sha256 = %s group by 1 order by 2 desc",
                (r["run_id"], r["env_sha256"]),
            ).fetchall()
            for k in rows:
                best = "" if k["best"] is None else f"，最高 {k['best']:.2f}"
                print(f"    {k['kind']}：{k['n']} 个{best}")


def main() -> int:
    p = argparse.ArgumentParser(prog="python -m research.evolve")
    p.add_argument("command", choices=["run", "status", "notes"])
    p.add_argument("--config", type=Path, default=HERE / "config.toml")
    args = p.parse_args()
    if args.command == "status":
        status()
        return 0
    try:
        settings = load(args.config)
        if args.command == "run":
            return runner.run(settings)
        url = Config.from_env().database_url
        with store.connect(url) as conn:
            runner.init_schema(conn)
            meter = Meter(url, *runner.upstream(), settings.prices, "note")
            for line in write_notes(conn, meter, settings.models[0]):
                print(line)
        return 0
    except (ValueError, OSError) as e:  # 配置和环境的问题，给一句话就够，不用堆栈
        print(e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

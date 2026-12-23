"""python -m research.gates [--no-lockbox] [候选编号 …]    不写编号就把所有候选跑一遍。输出给人看，含锁箱结果。

--no-lockbox：只跑到第二道门。写策略的模型见过锁箱那段行情时用。
"""

import sys

from research.gates.gates import run_all, run_gates
from research.mcp_server.server import Config
from research.registry import store

NAMES = {1: "打分", 2: "稳健性", 3: "锁箱", 4: "去重"}


def describe(candidate_id: int, results: list[dict]) -> str:
    last = results[-1]
    head = f"候选 {candidate_id}："
    first = results[0]["detail"]
    if first.get("score") is not None:
        head += f"分数 {first['score']:.2f}，夏普 {first['sharpe']:.2f}，"
    if last["passed"]:
        return head + (
            "四道门都过了" if last["gate"] == 4 else f"过了前 {last['gate']} 道门，锁箱没开"
        )
    why = "\n".join(f"    - {w}" for w in last["detail"]["failures"])
    return head + f"停在门 {last['gate']}（{NAMES[last['gate']]}）\n{why}"


def main() -> None:
    cfg = Config.from_env()
    args = sys.argv[1:]
    last_gate = 2 if "--no-lockbox" in args else 4
    with store.connect(cfg.database_url) as conn:
        store.init_schema(conn)
        if ids := [int(a) for a in args if a != "--no-lockbox"]:
            results = {i: run_gates(cfg, conn, i, last_gate=last_gate) for i in ids}
        else:
            results = run_all(cfg, conn, last_gate=last_gate)
        for i, r in results.items():
            print(describe(i, r))


if __name__ == "__main__":
    main()

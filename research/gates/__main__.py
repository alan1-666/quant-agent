"""python -m research.gates [--no-lockbox] [候选编号 …]    不写编号就把所有候选跑一遍。输出给人看，含锁箱结果。

--no-lockbox：只跑到第二道门。写策略的模型见过锁箱那段行情时用。

python -m research.gates start-paper 候选 --account 101 --instruments 1,2 [--capital 10000] [--leverage 1]
    过了门 4 的候选进模拟盘
python -m research.gates paper [候选编号 …]
    门 5：模拟盘和同期回测比。不写编号就查所有在模拟盘的
"""

import argparse
import json
import sys
import time

from research.gates import paper
from research.gates.gates import run_all, run_gates
from research.mcp_server.server import REPO, Config
from research.registry import spec, store

TRADER = REPO / "config/trader.example.json"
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


def too_long(instrument: dict, wasm: bytes) -> str:
    """预热比交易进程启动时补的历史还长，返回原因，够就是空的。

    交易进程自己也查（apps/trader/strategies.cpp 的 confirm），但那时候已经部署了，而一个候选只能部署一次。
    """
    minutes, count = spec.bars(wasm)
    trader = json.loads(TRADER.read_text())
    venue = next(v for v in trader["venues"] if v["name"] == instrument["venue"])
    most = venue.get("history_minutes", trader["history_minutes"])
    if minutes * count <= most:
        return ""
    return (f"预热要 {minutes * count} 分钟的历史，交易进程在 {venue['name']} 启动时最多补 {most} 分钟，装不上。"
            f"这个数来自 {TRADER.relative_to(REPO)}，交易机上补得更长的话先改它")  # fmt: skip


def start_paper(cfg: Config, conn, argv: list[str]) -> None:
    parser = argparse.ArgumentParser(prog="python -m research.gates start-paper")
    parser.add_argument("candidate", type=int)
    parser.add_argument("--account", type=int, required=True, help="交易机上的模拟账户")
    parser.add_argument(
        "--instruments", required=True, help="品种编号，逗号隔开，要和策略声明的一致"
    )
    parser.add_argument("--capital", type=int, default=10_000, help="整数美元")
    parser.add_argument("--leverage", type=int, default=1, help="整数倍")
    a = parser.parse_args(argv)
    ids = sorted({int(i) for i in a.instruments.split(",")})
    known = {i["id"]: i for i in json.loads(cfg.refdata.read_text())["instruments"]}
    if unknown := set(ids) - known.keys():
        raise SystemExit(f"{cfg.refdata.name} 里没有这些品种编号：{sorted(unknown)}")
    if (wasm := store.wasm(conn, a.candidate)) is None:
        raise SystemExit(f"候选 {a.candidate} 不存在或没有编译通过")
    if why := too_long(known[ids[0]], wasm):
        raise SystemExit(f"没有进模拟盘：{why}")
    strategy = store.start_paper(
        conn, a.candidate, account_id=a.account, capital=a.capital * 10**8, leverage_bp=a.leverage * 10_000, instruments=ids,
    )  # fmt: skip
    print(f"候选 {a.candidate} 进模拟盘，策略号 {strategy}")


def check_paper(cfg: Config, conn, ids: list[int]) -> None:
    """门 5。一个跑不出结果不影响别的，最后以非零退出。"""
    errors = []
    for i in ids or [d["candidate_id"] for d in store.deployments(conn) if d["stage"] == "PAPER"]:
        try:
            result = paper.run_paper_gate(cfg, conn, i, paper.aligned, time.time_ns())
            print(paper.describe(i, result))
        except Exception as e:
            errors.append(f"候选 {i}：没查成，{type(e).__name__}：{e}")
    if errors:
        sys.exit("\n".join(errors))


def main() -> None:
    cfg = Config.from_env()
    args = sys.argv[1:]
    if args and args[0] in ("start-paper", "paper"):
        with store.connect(cfg.database_url) as conn:
            store.init_schema(conn)
            if args[0] == "start-paper":
                return start_paper(cfg, conn, args[1:])
            return check_paper(cfg, conn, [int(a) for a in args[1:]])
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

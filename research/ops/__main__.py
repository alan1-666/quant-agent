"""研究机的定时自检：把「有没有断档、有没有停」写进 ops_check 表，由 Grafana 读表告警。

    python -m research.ops init                       建表、建看板要的视图。可以反复执行
    python -m research.ops check data  [--root 目录]   采集那台：录制、索引、失败的单元
    python -m research.ops check agent                跑 agent 那台：进化循环、失败的单元

这里不发通知。检查自己停了、机器整台没了，表里的时间就会变旧，Grafana 看时间也能发现。
"""

import argparse
import json
import subprocess
import time
from collections.abc import Callable
from functools import partial
from pathlib import Path

import psycopg

from research.chain import univ3
from research.data.hyperliquid import STALE_RUN_MS
from research.registry import store

RESEARCH = Path(__file__).resolve().parents[1]
# 录制单元 quant-<名>：写到 lake 下哪个目录，多久没跑算停了
RECORDS = {
    "hl-record": ("hyperliquid", STALE_RUN_MS),
    "hl-record-xyz": ("hyperliquid_xyz", STALE_RUN_MS),
    "book-record": ("books", 3_600_000),  # 每 10 分钟一轮
}
STALE_INDEX_S = 26 * 3600  # 定时器每 12 小时一次
STALE_EVOLVE_S = 2 * 3600  # 循环每轮都要调模型，这么久没有一笔就是卡住了
STALE_HEARTBEAT_S = 20 * 60  # 平时 10 秒一次。启动时先给种子打分，那一步最多 16 分钟，期间不报
Systemctl = Callable[..., str]


def init(conn: psycopg.Connection) -> None:
    # 视图放最后：它要读前面各处的表，也包括进化循环的，那台机器上可能还没跑过循环
    for name in ("registry", "ledger", "live", "evolve"):
        conn.execute((RESEARCH / name / "schema.sql").read_text())
    conn.execute((RESEARCH / "ledger/views.sql").read_text())


def systemctl(*args: str) -> str:
    return subprocess.run(["systemctl", *args], capture_output=True, text=True, check=True, timeout=30).stdout  # fmt: skip


def failed_units(ctl: Systemctl) -> list[str]:
    """失败了的，加上失败后在等自动重启的：后一种 systemd 不算 failed，一直重启一直失败的服务只看得到它。"""
    lines = ctl("list-units", "--state=failed,auto-restart", "--plain", "--no-legend", "quant-*").splitlines()  # fmt: skip
    return [line.split()[0] for line in lines if line.strip()]


def check_record(root: Path, now_s: float, failed: list[str], name: str) -> list[str]:
    """行情和盘口录制。缺口和单个品种失败由录制服务自己查，查到会以失败结束，这里不重读一遍数据。"""
    folder, stale_ms = RECORDS[name]
    path = root / "lake" / folder / "state.json"
    if not path.exists():
        return ["还没有录制过"]
    problems = []
    age_ms = now_s * 1000 - json.loads(path.read_text())["run_ms"]
    if age_ms > stale_ms:
        problems.append(f"上次录制是 {age_ms / 3_600_000:.0f} 小时前")
    if f"quant-{name}.service" in failed:
        problems.append(f"上一轮录制有洞或有品种失败，看 journalctl -u quant-{name}")
    return problems


def check_index(root: Path, now_s: float, ctl: Systemctl) -> list[str] | None:
    """链上索引，一轮三步：拉事件、取 gas 价、转 K 线。看头一步的文件有没有在增加，再看最后一步的
    K 线有没有重写：中间哪步失败都到不了最后，只看事件文件发现不了。

    返回 None 表示定时器没开（v0.9 起停着，等节点密钥），不算问题。
    """
    if ctl("show", "quant-chain-index.timer", "-p", "UnitFileState").strip() != "UnitFileState=enabled":  # fmt: skip
        return None
    lake = root / "lake/uniswap_v3_arb" / univ3.NAME
    starts = univ3.chunks(lake)
    if not starts:
        return ["还没有数据"]
    problems = []
    age_s = now_s - max(p.stat().st_mtime for p in lake.glob("*.parquet"))
    if age_s > STALE_INDEX_S:
        problems.append(f"最近一段是 {age_s / 3600:.0f} 小时前拉到的")
    if missing := (starts[-1] - starts[0]) // univ3.CHUNK + 1 - len(starts):
        problems.append(f"中间缺 {missing} 段")
    bars = root / "col/uniswap_v3_arb" / univ3.NAME / "bars/meta.json"  # 每轮最后写它
    if not bars.exists():
        problems.append("事件有了，还没转出 K 线")
    elif (age_s := now_s - bars.stat().st_mtime) > STALE_INDEX_S:
        problems.append(f"K 线是 {age_s / 3600:.0f} 小时前转的，看 journalctl -u quant-chain-index")
    return problems


def check_evolve(conn, now_s: float, ctl: Systemctl) -> list[str] | None:
    """进化循环。返回 None 表示没有启用（人停的），不算问题。

    服务开没开问 systemd，在做什么、为什么停着看它自己写的 evolve_run。暂停和跑完也报：
    这时候什么都没产出，是调预算、换一轮，还是关掉，要人来定。

    心跳只说明进程活着。说自己在跑、却很久没调过模型的，也算停了。起点取三者里最晚的：
    最近一笔模型费用、这次启动的时间、今天零点（UTC）。取零点是因为前一天可能停在预算上。
    """
    out = ctl("show", "quant-evolve.service", "--timestamp=unix", "-p", "UnitFileState,ActiveState,ActiveEnterTimestamp")  # fmt: skip
    unit = dict(line.split("=", 1) for line in out.splitlines() if line)
    if unit["UnitFileState"] != "enabled":
        return None
    row = conn.execute(
        "select run_id, state, reason, iteration, extract(epoch from heartbeat)::float8 as beat from evolve_run order by heartbeat desc limit 1"
    ).fetchone()
    ended = {"finished": "跑完了 {iteration} 次，要接着跑就换个 run 名字或者调大 iterations", "failed": "出错停下了：{reason}"}  # fmt: skip
    if row and row["state"] in ended:
        return [f"{row['run_id']} " + ended[row["state"]].format(**row)]
    if unit["ActiveState"] != "active":
        return [f"服务没在跑（{unit['ActiveState']}），看 journalctl -u quant-evolve"]
    if row is None:
        return ["服务在跑，但库里没有它的运行记录"]
    if (silent_s := now_s - row["beat"]) > STALE_HEARTBEAT_S:
        return [f"服务在跑，但 {row['run_id']} 已经 {silent_s / 60:.0f} 分钟没有报过状态"]
    if row["state"] == "paused_budget":
        return [f"{row['run_id']} 因为预算暂停着：{row['reason']}"]
    last = conn.execute(
        "select extract(epoch from max(created))::float8 as last from llm_usage where source = 'openevolve'"
    ).fetchone()["last"]
    started = float(unit["ActiveEnterTimestamp"].removeprefix("@"))
    idle_s = now_s - max(last or 0, started, now_s // 86_400 * 86_400)
    if idle_s > STALE_EVOLVE_S:
        why = f"，在等模型接口：{row['reason']}" if row["state"] == "waiting_upstream" else ""
        return [f"服务在跑，但 {idle_s / 3600:.1f} 小时没有调过模型{why}"]
    return []


def save(conn, name: str, problems: list[str] | None) -> None:
    if problems is None:
        conn.execute("delete from ops_check where name = %s", (name,))
        return
    detail = "；".join(problems)[:1000] or "正常"
    conn.execute(
        "insert into ops_check (name, ok, detail) values (%s, %s, %s) "
        "on conflict (name) do update set ok = excluded.ok, detail = excluded.detail, at = now()",
        (name, not problems, detail),
    )
    print(f"{name}：{detail}")


def check(conn, role: str, root: Path, ctl: Systemctl = systemctl) -> None:
    now_s = time.time()
    failed = failed_units(ctl)
    if role == "data":
        # 录制失败单独报，不在 units 里再报一遍
        others = [u for u in failed if u not in {f"quant-{n}.service" for n in RECORDS}]
        checks = {n: partial(check_record, root, now_s, failed, n) for n in RECORDS}
        checks["chain-index"] = lambda: check_index(root, now_s, ctl)
    else:
        others = failed
        checks = {"evolve": lambda: check_evolve(conn, now_s, ctl)}
    checks[f"units-{role}"] = lambda: [f"{u} 失败了" for u in others]
    for name, run in checks.items():
        try:
            problems = run()
        except Exception as e:  # noqa: BLE001 一项查不了不耽误别的；查不了本身就是问题，照样告警
            problems = [f"查不了：{e!r}"]
        save(conn, name, problems)


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)  # fmt: skip
    sub = p.add_subparsers(dest="command", required=True)
    sub.add_parser("init")
    c = sub.add_parser("check")
    c.add_argument("role", choices=["data", "agent"])
    c.add_argument("--root", type=Path, default=Path("data"))
    args = p.parse_args(argv)
    with store.connect() as conn:
        if args.command == "init":
            init(conn)
            print("表和视图建好了")
        else:
            check(conn, args.role, args.root)


if __name__ == "__main__":
    main()

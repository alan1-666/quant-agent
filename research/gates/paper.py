"""晋级门 5：模拟盘连续跑满 14 天，和同一段时间的回测对得上。过了以后由人批准（门 6，research/approval）。

前提是行情一致、策略一致这两项已经对过（架构文档 §7.3）；这里只看第三项，成交带来的偏差。
"""

import json
import tempfile
from collections.abc import Callable
from dataclasses import asdict, dataclass
from datetime import UTC, datetime
from pathlib import Path

from psycopg.types.json import Jsonb

from research.gates.evaluate import START
from research.gates.gates import fingerprint
from research.mcp_server.server import DAY_NS, Config
from research.registry import store

MIN_DAYS = 14
MIN_COVER = 0.95  # 一天里至少这么多分钟有权益记录，才算跑满
EDGE_NS = 5 * 60 * 10**9  # 比对的起点和终点前这么久以内要有权益记录，和 research.align 要求的一样


@dataclass(frozen=True)
class Deviation:
    """同一段时间模拟盘和回测差多少。阈值和判断都在比对函数那边，这里只认结论，数字留给人看。"""

    ok: bool
    paper_return: float
    backtest_return: float
    paper_fills: int
    backtest_fills: int
    breaches: list[str]  # 超了阈值的，一条一句话
    metrics: dict[str, float]


# （配置，数据库连接，部署，模块，开始，结束）→ 偏差。时间是 UTC 纳秒，都在零点。
Compare = Callable[[Config, object, dict, bytes, int, int], Deviation]


def aligned(cfg: Config, conn, d: dict, wasm: bytes, start_ns: int, end_ns: int) -> Deviation:
    """跑一遍同期回测，交给对齐测试的第三项去比。两边的字段名只在这里对一次。"""
    from research.align import compare, load  # 另一个模块；合进来之前这里报导入错误

    end = datetime.fromtimestamp(end_ns // 10**9, UTC).date()
    params = {"from": START.isoformat(), "to": end.isoformat(), "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive",
              "capital": d["capital"], "leverage_bp": d["leverage_bp"]}  # fmt: skip
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "strategy.wasm").write_bytes(wasm)
        code, stderr = cfg.run_backtest(cfg, out / "strategy.wasm", params, out)
        if code not in (0, 3):
            raise RuntimeError(f"回测程序退出码 {code}：{stderr.strip()}")
        book, capital = load.backtest_book(out)
        leverage_bp = json.loads((out / "result.json").read_text())["params"]["leverage_bp"]
    if (capital, leverage_bp) != (d["capital"], d["leverage_bp"]):
        raise RuntimeError(f"回测用的资金和杠杆是 {capital}、{leverage_bp}，模拟盘是 {d['capital']}、{d['leverage_bp']}，没法比")  # fmt: skip
    live = load.live_book(conn, d["paper_account_id"], d["strategy_id"])
    r = compare.compare_fills(live, book, load.instruments(cfg.refdata), capital, start_ns, end_ns, compare.load_rules())  # fmt: skip
    s = r.summary
    return Deviation(
        ok=r.ok, paper_return=s["live_return"], backtest_return=s["backtest_return"],
        paper_fills=s["live_fills"], backtest_fills=s["backtest_fills"],
        breaches=[f"{b['metric']} 是 {b['value']:.4g}，阈值 {b['limit']:g}" for b in r.breaches],
        metrics={b: s[b] for b in ("unmatched", "price_bp", "position_gap", "fee_bp", "return_bp")},
    )  # fmt: skip


def full_days(conn, strategy_id: int, account_id: int, since_ns: int, now_ns: int) -> tuple[int, int]:  # fmt: skip
    """最近一段连续跑满的日子，返回（开始，结束）纳秒，都在零点；没有就是 (0, 0)。

    中间断过一天就从头数：断了以后两边的持仓不一样，再比就没有意义。
    两头的零点要能取到权益，才算得出这段时间的收益。取不到的（比如第一天是 00:30 才启动的）往里缩到能取到的零点。
    """
    mine = "from live_equity where strategy_id = %(id)s and account_id = %(account)s and mode = 'paper' and ts_ns >= %(since)s and ts_ns <= %(today)s"
    args = {"id": strategy_id, "account": account_id, "since": since_ns, "today": now_ns // DAY_NS * DAY_NS,
            "day": DAY_NS, "need": MIN_COVER * 1440, "edge": EDGE_NS}  # fmt: skip
    full = {r["day"] for r in conn.execute(
        f"select ts_ns / %(day)s as day {mine} group by 1 having count(distinct ts_ns / 60000000000) >= %(need)s", args)}  # fmt: skip
    if not full:
        return 0, 0
    first = last = max(full)
    while first - 1 in full:
        first -= 1
    # 每条记录归到它后面最近的零点，正好在零点的归自己
    edges = [r["day"] for r in conn.execute(
        f"select distinct (ts_ns + %(day)s - 1) / %(day)s as day {mine} "
        "and (ts_ns + %(day)s - 1) / %(day)s * %(day)s - ts_ns <= %(edge)s", args)]  # fmt: skip
    edges = [d for d in edges if first <= d <= last + 1]
    return (min(edges) * DAY_NS, max(edges) * DAY_NS) if edges else (0, 0)


def run_paper_gate(cfg: Config, conn, candidate_id: int, compare: Compare, now_ns: int) -> dict:
    d = next((d for d in store.deployments(conn) if d["candidate_id"] == candidate_id), None)
    if d is None or d["stage"] != "PAPER":
        raise ValueError(f"候选 {candidate_id} 不在模拟盘")
    since = store.entered_paper(conn, candidate_id)
    start, end = full_days(conn, d["strategy_id"], d["paper_account_id"], since, now_ns)
    days = (end - start) // DAY_NS
    detail = {"days": days, "start_ns": start, "end_ns": end}
    if days < MIN_DAYS:
        detail["failures"] = [f"连续跑满的只有 {days} 天，至少要 {MIN_DAYS} 天"]
    else:
        got = compare(cfg, conn, d, store.wasm(conn, candidate_id), start, end)
        detail |= asdict(got) | {"failures": list(got.breaches)}
        if not got.paper_fills or not got.backtest_fills:
            detail["failures"].append("有一边没有成交，看不出偏差")
        elif not got.ok and not got.breaches:
            detail["failures"].append("比对没通过，但没说是哪一项")
    passed = not detail["failures"]
    conn.execute(
        "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, 5, %s, %s, %s) "
        "on conflict (candidate_id, gate, env_sha256) do update set passed = excluded.passed, detail = excluded.detail, created = now()",
        (candidate_id, fingerprint(cfg), passed, Jsonb(json.loads(json.dumps(detail)))),
    )
    return {"gate": 5, "passed": passed, "detail": detail}


def describe(candidate_id: int, result: dict) -> str:
    d = result["detail"]
    text = f"候选 {candidate_id}：模拟盘连续跑满 {d['days']} 天"
    if "metrics" in d:
        text += (
            f"\n  收益 模拟盘 {d['paper_return']:.2%}，回测 {d['backtest_return']:.2%}"
            f"\n  成交 模拟盘 {d['paper_fills']} 笔，回测 {d['backtest_fills']} 笔"
            f"\n  偏差 {'，'.join(f'{k} {v:.4g}' for k, v in d['metrics'].items())}"
        )
    return text + ("\n  过了门 5，可以由人批准" if result["passed"] else "\n  没过：" + "；".join(d["failures"]))  # fmt: skip

"""晋级门 1 到 4。前一道过了才跑下一道，结果都入库；锁箱的结果只在这里和给人看的报告里出现。

1 打分       分数过线
2 稳健性     成本翻倍还赚；参数各改 ±20% 不崩；去掉最赚的几笔还赚；最近一年没有明显变差
3 锁箱       先按试过的版本总数扣掉运气成分，过了才打开锁箱跑一次
4 去重       和已经入选的策略日收益相关不高
"""

import hashlib
import json
from datetime import date
from math import e as EULER
from math import sqrt
from pathlib import Path
from statistics import NormalDist

import numpy as np
from psycopg.types.json import Jsonb

from research.gates import params
from research.gates.evaluate import (
    YEAR_DAYS,
    Run,
    StrategyFailed,
    backtest,
    circuit,
    data_range,
    grade_run,
    rules,
    sharpe,
    stuck,
    train_range,
)  # fmt: skip
from research.mcp_server.server import DAY_NS, REPO, Config, env_fingerprint
from research.registry import store

NORMAL = NormalDist()
SELECTED = ("DEDUP", "PAPER", "LIVE_SMALL", "LIVE")


def fingerprint(cfg: Config) -> str:
    """引擎和数据之外，门的规则变了，旧结果也不算数。"""
    h = hashlib.sha256(env_fingerprint(cfg).encode())
    for f in (*sorted(Path(__file__).parent.glob("*.py")), REPO / "config/research.json"):
        h.update(f.read_bytes())
    h.update(cfg.lockbox_start.isoformat().encode())
    return h.hexdigest()


def luck_sharpe(trials: int, years: float) -> float:
    """试 trials 个毫无本事的策略，其中最好的那个夏普大约会有多高。

    没有本事的策略，夏普的抽样误差约是 1/√年数，再乘上 trials 个标准正态里最大值的期望。
    ponytail: 把每个版本都当成互相独立的，改几个字的版本也算一次，所以偏严。
    """
    if trials < 2:
        return 0.0
    gamma = 0.5772156649
    z = NORMAL.inv_cdf
    return ((1 - gamma) * z(1 - 1 / trials) + gamma * z(1 - 1 / (trials * EULER))) / sqrt(years)


def deflated_sharpe(daily: np.ndarray, trials: int) -> float:
    """真实夏普高于「纯靠运气能到的夏普」的概率（Bailey 和 López de Prado，2014）。"""
    sr = sharpe(daily) / sqrt(YEAR_DAYS)
    base = luck_sharpe(trials, len(daily) / YEAR_DAYS) / sqrt(YEAR_DAYS)
    x = (daily - daily.mean()) / daily.std()
    skew, kurt = float((x**3).mean()), float((x**4).mean())
    spread = sqrt(max(1 - skew * sr + (kurt - 1) / 4 * sr * sr, 1e-12))
    return NORMAL.cdf((sr - base) * sqrt(len(daily) - 1) / spread)


def robustness(cfg: Config, source: str, wasm: bytes, run: Run, r: dict) -> tuple[bool, dict]:
    failures = []
    dear = backtest(cfg, wasm, *train_range(cfg), cost_mult=r["cost_mult"])
    if dear.total <= 0:
        failures.append(f"成本乘 {r['cost_mult']} 以后收益是 {dear.total:.1%}")

    top = np.sort(run.trades)[::-1][: max(1, int(np.ceil(len(run.trades) * r["top_trades"])))]
    initial = float(run.result["equity"]["initial"])
    without_top = run.total - float(top.sum()) / initial
    if without_top <= 0:
        failures.append(f"去掉最赚的 {len(top)} 笔（共 {len(run.trades)} 笔）后收益是 {without_top:.1%}")  # fmt: skip

    last_year = sharpe(run.daily[-YEAR_DAYS:])
    if last_year < run.sharpe * r["last_year_keep"]:
        failures.append(f"最近一年夏普 {last_year:.2f}，整段是 {run.sharpe:.2f}")

    shifted = {}
    if loose := params.loose_numbers(source):
        failures.append(f"正文里有没提成常量的数字，没法改动着测：{'、'.join(loose[:8])}")
    else:
        for name, variant in params.variants(source, r["param_shift"]):
            built = cfg.build(variant)
            if built.wasm is None:
                shifted[name] = None
                failures.append(f"{name} 以后编译不过")
                continue
            try:
                shifted[name] = round(backtest(cfg, built.wasm, *train_range(cfg)).sharpe, 3)
            except StrategyFailed as e:
                shifted[name] = None
                failures.append(f"{name} 以后跑不完：{str(e)[:200]}")
                continue
            if shifted[name] < run.sharpe * r["param_keep"]:
                failures.append(f"{name} 以后夏普从 {run.sharpe:.2f} 变成 {shifted[name]:.2f}")
    return not failures, {
        "failures": failures, "double_cost_return": dear.total, "without_top_trades": without_top,
        "trades": len(run.trades), "last_year_sharpe": round(last_year, 3), "param_sharpes": shifted,
        "params": [f"{p.name}={p.text}" for p in params.find(source)], "fixed": params.fixed(source),
        "circuit": circuit(run, r["circuit"]),
    }  # fmt: skip


class NotOpened(RuntimeError):
    """锁箱现在不能开。没有记录，也不算用掉，条件够了可以再来。"""


def same_strategy(a: Run, b: Run, r: dict) -> bool:
    """两份源码是不是同一个策略：训练段里两边都开始交易以后，每天的盈亏几乎一样。

    按行为认，不比文本，也不比编译出的字节：中间多一个空行，报错里的行号就变了，字节跟着变，策略还是那个策略。
    开头还没交易的日子不比，否则把 warmup_bars 写大一点就成了「另一个策略」。
    """
    x, y = common_days(a, b)
    both = (np.cumsum(x != 0) > 0) & (np.cumsum(y != 0) > 0)
    x, y = x[both], y[both]
    if len(x) < r["min_days"] or x.std() == 0 or y.std() == 0:
        return False  # 重叠的日子太少，碰巧拿着同样的仓位也会很像，不能就此认成同一个
    return float(np.corrcoef(x, y)[0, 1]) >= r["lockbox_same"]


def first_opening(conn, run: Run, r: dict) -> dict | None:
    """开过锁箱的候选里，和 run 是同一个策略的那一个。

    拿开的时候记下的每天盈亏来比，不重跑它的模块：策略接口一升级老模块就跑不了，要靠重跑的话，以后的新策略全都比不了，锁箱再也开不了。
    """
    # 只和真正开过的比，沿用别人结果的那些行不比：一个像一个地传下去，最后会把不像的也认成同一个
    rows = conn.execute(
        "select o.candidate_id, o.result, o.daily, o.end_ns from lockbox_opening o join candidate c on c.id = o.candidate_id "
        "and c.source_sha256 = o.source_sha256 order by o.opened"
    ).fetchall()
    for row in rows:
        if same_strategy(run, Run({}, np.array(row["daily"]), np.array([]), row["end_ns"], {}), r):
            return row
    return None


def enough_days(days: int, r: dict) -> None:
    # 配置写成 0 也至少要 1 天：一天都没有的话，下面切出来的是整个训练段，会被当成锁箱的成绩记下来
    need = max(r["lockbox_min_days"], 1)
    if days < need:
        raise NotOpened(f"这个策略的品种在锁箱期里只有 {max(days, 0)} 天行情，至少要 {need} 天，还差 {need - days} 天。锁箱没有打开")  # fmt: skip


def run_lockbox(cfg: Config, wasm: bytes, end: date, r: dict) -> dict:
    enough_days((end - cfg.lockbox_start).days, r)  # 先粗看一眼，免得白跑
    try:
        # 连着训练段一起跑，只统计锁箱那几天。单独跑的话，要看 200 天均线的策略光攒 K 线就把锁箱用完了
        run = backtest(cfg, wasm, train_range(cfg)[0], end)
    except StrategyFailed as e:
        return {"error": str(e)[:1000], "end": end.isoformat()}
    # 按实际跑到的那天数回去，不按 end 数：策略的品种比别的先断，照 end 数会把训练段算进来
    opened = np.datetime64(cfg.lockbox_start, "ns").astype("i8")
    days = -int((opened - run.end_ns) // DAY_NS)
    enough_days(days, r)
    daily = run.daily[-days:]
    curve = 1 + np.concatenate([[0.0], np.cumsum(daily)])
    return {
        "sharpe": sharpe(daily), "total_return": float(curve[-1] - 1), "days": len(daily),
        "max_drawdown": float((curve / np.maximum.accumulate(curve) - 1).min()), "stuck": stuck(run.result), "end": end.isoformat(),
    }  # fmt: skip


def open_lockbox(cfg: Config, conn, candidate: dict, wasm: bytes, run: Run, end: date, r: dict) -> dict:  # fmt: skip
    """同一个策略只开一次，之后永远返回第一次的结果，和当时开的是哪个候选。run 是这份源码在训练段的回测。"""
    key = candidate["source_sha256"]
    find = "select candidate_id, result from lockbox_opening where source_sha256 = %s"
    if row := conn.execute(find, (key,)).fetchone():
        return row
    row = first_opening(conn, run, r) or {
        "candidate_id": candidate["id"], "result": run_lockbox(cfg, wasm, end, r),
    }  # fmt: skip
    conn.execute(
        "insert into lockbox_opening (source_sha256, candidate_id, result, daily, end_ns) values (%s, %s, %s, %s, %s) on conflict do nothing",
        (key, row["candidate_id"], Jsonb(row["result"]), run.daily.tolist(), run.end_ns),
    )
    return conn.execute(find, (key,)).fetchone()


def lockbox(cfg: Config, conn, candidate: dict, wasm: bytes, run: Run, end: date, r: dict) -> tuple[bool, dict]:  # fmt: skip
    trials = conn.execute("select count(distinct source_sha256) as n from candidate where status = 'built'").fetchone()["n"]  # fmt: skip
    odds = deflated_sharpe(run.daily, trials)
    detail = {
        "trials": trials, "luck_sharpe": round(luck_sharpe(trials, len(run.daily) / YEAR_DAYS), 3),
        "deflated_sharpe": round(odds, 4), "opened": False, "failures": [],
    }  # fmt: skip
    if odds < r["deflated_sharpe"]:
        detail["failures"].append(
            f"一共试过 {trials} 个版本，光靠运气最好的就能到夏普 {detail['luck_sharpe']:.2f}；"
            f"它的 {run.sharpe:.2f} 是真本事的把握只有 {odds:.0%}。锁箱没有打开"
        )
        return False, detail
    try:
        row = open_lockbox(cfg, conn, candidate, wasm, run, end, r)
    except NotOpened as e:
        detail["failures"].append(str(e))
        return False, detail
    result, first = row["result"], row["candidate_id"]
    detail |= {"opened": True, "opened_by": first, "lockbox": result}
    whose = "" if first == candidate["id"] else f"（和候选 {first} 是同一个策略，沿用它那次的结果，没有重开）"  # fmt: skip
    if "error" in result:
        detail["failures"].append(f"锁箱段跑不完：{result['error']}{whose}")
    elif result["stuck"]:
        detail["failures"].append(result["stuck"] + whose)
    elif result["sharpe"] < r["lockbox_sharpe"]:
        detail["failures"].append(f"锁箱段夏普 {result['sharpe']:.2f}{whose}")
    return not detail["failures"], detail


def common_days(a: Run, b: Run) -> tuple[np.ndarray, np.ndarray]:
    """两边都有的那些天的日收益，同一个下标是同一天。起点会不同（上市晚），终点也会（用到的币先下架）。"""
    end = min(a.last_day, b.last_day)
    x, y = (r.daily[: max(0, len(r.daily) - (r.last_day - end))] for r in (a, b))
    n = min(len(x), len(y))
    return x[len(x) - n :], y[len(y) - n :]


def duplicates(cfg: Config, conn, candidate: dict, run: Run, r: dict) -> tuple[bool, dict]:
    rows = conn.execute(
        "select id, wasm from candidate where stage = any(%s) and id <> %s order by id",
        (list(SELECTED), candidate["id"]),
    ).fetchall()
    found, failures = {}, []
    for row in rows:
        try:
            other = backtest(cfg, row["wasm"], *train_range(cfg))
        except StrategyFailed as e:
            found[row["id"]] = None
            failures.append(f"已入选的候选 {row['id']} 现在跑不了，没法判断是不是重复，要人来看，用不了的先下线：{str(e)[:200]}")  # fmt: skip
            continue
        x, y = common_days(run, other)
        if len(x) < r["min_days"] or x.std() == 0 or y.std() == 0:
            # 算不出来不等于不重复，不能放过去
            found[row["id"]] = None
            failures.append(f"和已入选的候选 {row['id']} 只有 {len(x)} 天重叠，或者那段时间有一方没有仓位，没法判断是不是重复。要人来看")  # fmt: skip
            continue
        found[row["id"]] = c = round(float(np.corrcoef(x, y)[0, 1]), 3)
        if c >= r["max_correlation"]:
            failures.append(f"和已入选的候选 {row['id']} 日收益相关 {c:.2f}")
    return not failures, {"failures": failures, "correlations": found}


def run_gates(
    cfg: Config, conn, candidate_id: int, lockbox_end: date | None = None, last_gate: int = 4
) -> list[dict]:
    """从门 1 跑到第一道没过的为止。last_gate 是 2 就不碰锁箱。同样的引擎、数据和规则下已经有结果的，直接用。"""
    r, env = rules(), fingerprint(cfg)
    cand = store.get(conn, candidate_id)
    if cand is None or cand["status"] != "built":
        raise ValueError(f"候选 {candidate_id} 不存在或没有编译通过")
    find = "select gate, passed, detail from gate_result where candidate_id = %s and env_sha256 = %s order by gate"
    done = {row["gate"]: row for row in conn.execute(find, (candidate_id, env)).fetchall()}
    wasm, source = store.wasm(conn, candidate_id), cand["source"]
    run: Run | None = None
    out = []
    for gate in range(1, last_gate + 1):
        # 门 3 的版本总数、门 4 的已入选名单会变，所以这两道每次重算；锁箱本身不会重开
        if gate in done and gate < 3:
            out.append(done[gate])
        else:
            try:
                run = run or backtest(cfg, wasm, *train_range(cfg))
            except StrategyFailed as e:
                passed, detail = False, {"failures": [str(e)]}
            else:
                if gate == 1:
                    g = grade_run(run, source, r)
                    passed = g.raw is not None and g.raw > r["min_score"]
                    why = g.reason or f"分数 {g.raw:.2f}，要高于 {r['min_score']}"
                    detail = {"score": g.raw, **g.detail, "failures": [] if passed else [why]}
                elif gate == 2:
                    passed, detail = robustness(cfg, source, wasm, run, r)
                elif gate == 3:
                    end = lockbox_end or data_range(cfg)[1]
                    passed, detail = lockbox(cfg, conn, cand, wasm, run, end, r)
                else:
                    passed, detail = duplicates(cfg, conn, cand, run, r)
            conn.execute(
                "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, %s, %s, %s, %s) "
                "on conflict (candidate_id, gate, env_sha256) do update set passed = excluded.passed, detail = excluded.detail, created = now()",
                (candidate_id, gate, env, passed, Jsonb(json.loads(json.dumps(detail)))),
            )
            out.append({"gate": gate, "passed": passed, "detail": detail})
        if not out[-1]["passed"]:
            break
    passed = sum(g["passed"] for g in out)
    # 只动门 1 到 4 管的阶段；已经在模拟盘或实盘的，由人来改
    to = ("CANDIDATE", "CANDIDATE", "ROBUST", "LOCKBOX", "DEDUP")[passed]
    if store.get(conn, candidate_id)["stage"] in store.GATE_STAGES:
        store.set_stage(conn, candidate_id, to, who="gates", why=f"过了 {passed} 道门")
    return out


def run_all(
    cfg: Config, conn, lockbox_end: date | None = None, last_gate: int = 4
) -> dict[int, list[dict]]:
    """所有编译通过的候选跑一遍。分数高的先过门 4，这样两个相似的策略里留下的是好的那个。"""
    ids = [
        r["id"] for r in conn.execute("select id from candidate where status = 'built' order by id")
    ]
    r, scores = rules(), {}
    for i in ids:
        try:
            g = grade_run(
                backtest(cfg, store.wasm(conn, i), *train_range(cfg)),
                store.get(conn, i)["source"],
                r,
            )
            scores[i] = g.score
        except StrategyFailed:
            scores[i] = 0.0
    return {i: run_gates(cfg, conn, i, lockbox_end, last_gate) for i in sorted(ids, key=lambda i: -scores[i])}  # fmt: skip

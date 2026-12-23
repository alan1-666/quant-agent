"""衰减监控：实盘表现明显不如回测的策略，自动降回模拟盘（架构文档 §8.5）。每天跑一次。

    python -m research.live.decay

算的都是「每天的盈亏 ÷（资金 × 杠杆）」，和回测 1 倍杠杆的口径一样，回撤才能直接比。
降级不需要人；要再进实盘，得重新批准。
"""

import json
import sys
import time

import numpy as np
from psycopg.types.json import Jsonb

from research.gates.evaluate import backtest, rolling_sharpe, sharpe, train_range
from research.mcp_server.server import DAY_NS, Config
from research.registry import store

WINDOW = 60  # 天
QUANTILE = 0.05
DRAWDOWN_MULT = 1.5


def drawdown(daily: np.ndarray) -> float:
    """最大回撤，负数。本金固定，所以盈亏是累加不是连乘。"""
    return float(rolling_drawdown(daily, len(daily))[0])


def rolling_drawdown(daily: np.ndarray, window: int) -> np.ndarray:
    w = np.lib.stride_tricks.sliding_window_view(daily, window)
    curve = 1 + np.pad(np.cumsum(w, axis=1), ((0, 0), (1, 0)))
    return (curve / np.maximum.accumulate(curve, axis=1) - 1).min(axis=1)


def judge(live: np.ndarray, full_days: int, tested: np.ndarray) -> dict:
    """live 是实盘每天的盈亏，前 full_days 天是完整的，后面最多还有今天没过完的一天；tested 是回测的。"""
    worst, limit = drawdown(live), drawdown(tested) * DRAWDOWN_MULT
    out = {"days": full_days, "drawdown": worst, "drawdown_limit": limit, "failures": []}
    if worst < limit:
        out["failures"].append(f"实盘回撤 {worst:.1%}，超过回测最大回撤的 {DRAWDOWN_MULT} 倍（{limit:.1%}）")  # fmt: skip
    if full_days >= WINDOW:
        recent = live[full_days - WINDOW : full_days]
        for name, mine, dist in (
            ("夏普", sharpe(recent), rolling_sharpe(tested, WINDOW)),
            ("回撤", drawdown(recent), rolling_drawdown(tested, WINDOW)),
        ):
            floor = float(np.quantile(dist, QUANTILE))
            out[f"{WINDOW}天{name}"] = {"live": mine, "floor": floor}
            if mine < floor:
                out["failures"].append(f"最近 {WINDOW} 天{name} {mine:.3f}，比回测里 {1 - QUANTILE:.0%} 的同长度窗口都差（界线 {floor:.3f}）")  # fmt: skip
    return out


def current_terms(conn, d: dict) -> tuple[int, dict]:
    """现在这套条件（阶段、账户、资金、杠杆）从什么时候开始，返回（纳秒，条件）。

    换了条件就重新开始算：资金变了要入金，权益会跳一下，跨着算会把入金当成盈利。
    只是续签、条件没变的，接着算，不然每次续签都能把 60 天清零。
    """
    rows = conn.execute(
        "select payload, (extract(epoch from created) * 1000000)::bigint * 1000 as ns from approval "
        "where candidate_id = %s and (%s::timestamptz is null or created > %s) order by id desc",
        (d["candidate_id"], d["demoted_at"], d["demoted_at"]),
    ).fetchall()
    keys = ("stage", "account_id", "max_capital", "max_leverage_bp")
    terms = [{k: p[k] for k in keys} for p in (json.loads(r["payload"]) for r in rows)]
    if not terms:
        raise ValueError(f"策略 {d['strategy_id']} 在 {d['stage']}，登记库里却没有对应的批准")
    n = next((i for i, t in enumerate(terms) if t != terms[0]), len(terms))
    return rows[n - 1]["ns"], terms[0]


def live_daily(conn, d: dict, now_ns: int) -> tuple[np.ndarray, int, int]:
    """实盘每天的盈亏、其中完整的天数、最后一条权益的时间。还没有数据时盈亏是空的，时间是这套条件开始的时候。"""
    since, terms = current_terms(conn, d)
    # 零点整的那条算前一天的收盘，和回测的口径一样
    rows = conn.execute(
        "select distinct on (day) (ts_ns - 1) / %(day)s as day, ts_ns, "
        "first_value(equity) over w as first, first_value(ts_ns) over w as first_ts, equity from live_equity "
        "where strategy_id = %(id)s and account_id = %(account)s and mode = 'live' and ts_ns >= %(since)s and ts_ns <= %(now)s "
        "window w as (order by ts_ns) order by day, ts_ns desc",
        {"day": DAY_NS, "id": d["strategy_id"], "account": terms["account_id"], "since": since, "now": now_ns},
    ).fetchall()  # fmt: skip
    last = rows[-1]["ts_ns"] if rows else since
    # 第一条是起点，从它那天开始算；它自己正好在零点的话，不能当成前一天的收盘
    first_day = rows[0]["first_ts"] // DAY_NS if rows else 0
    rows = [r for r in rows if r["day"] >= first_day]
    if not rows:
        return np.empty(0), 0, last
    pnl = np.zeros(rows[-1]["day"] - first_day + 1, dtype="<i8")  # 中间缺的天记 0，盈亏落在下一天
    prev = rows[0]["first"]
    for r in rows:
        pnl[r["day"] - first_day] = r["equity"] - prev
        prev = r["equity"]
    # 停了一天以上的，最后那天多半没记完，只有记到零点才算完整
    today = last // DAY_NS if now_ns - last > DAY_NS else (now_ns - 1) // DAY_NS
    full = min(len(pnl), today - first_day)
    return pnl / (terms["max_capital"] * terms["max_leverage_bp"] / 10_000), full, last


def check_one(cfg: Config, conn, d: dict, event: tuple[int, int], now_ns: int) -> str:
    """查一个策略，该降就降，返回一句话。event 是要写事件时用的（boot, seq）。"""
    pnl, full, last = live_daily(conn, d, now_ns)
    text, silent = "还没有实盘数据", now_ns - last > DAY_NS
    if len(pnl):
        tested = backtest(cfg, store.wasm(conn, d["candidate_id"]), *train_range(cfg)).daily
        result = judge(pnl, full, tested[np.flatnonzero(tested)[0] :])  # 攒 K 线那段没有仓位，不算
        if result["failures"]:
            why = "；".join(result["failures"])
            with conn.transaction():
                store.set_stage(conn, d["candidate_id"], "PAPER", who="decay", why=why)
                conn.execute(
                    "insert into live_event (boot, seq, ts_ns, kind, scope, detail) values (%s, %s, %s, 'demoted', %s, %s)",
                    (*event, now_ns, f"strategy:{d['strategy_id']}", Jsonb(result)),
                )
            text = f"降回模拟盘。{why}"
        else:
            text = f"正常，{result['days']} 天，回撤 {result['drawdown']:.1%}"
    # 放在最后：已有的数据就能说明它不行的，先降下来，再说看不见
    if silent:
        raise ValueError(f"已经 {(now_ns - last) / DAY_NS:.1f} 天没有实盘权益，监控看不见它。只看之前的数据：{text}")  # fmt: skip
    return text


def check(cfg: Config, conn, now_ns: int) -> tuple[list[str], list[str]]:
    """查一遍所有实盘策略，该降的降。返回（每个策略一句话，出错的）。一个出错不影响查别的。"""
    lines, errors = [], []
    for seq, d in enumerate(d for d in store.deployments(conn) if d["stage"] in store.LIVE_STAGES):
        name = f"策略 {d['strategy_id']}（候选 {d['candidate_id']}，{d['stage']}）"
        try:
            lines.append(f"{name}：{check_one(cfg, conn, d, (now_ns, seq), now_ns)}")
        except Exception as e:  # 包括降级本身出错，比如跑回测的时候人刚好把它下线了
            errors.append(f"{name}：{type(e).__name__}：{e}")
    return lines, errors


def main() -> None:
    cfg = Config.from_env()
    with store.connect(cfg.database_url) as conn:
        lines, errors = check(cfg, conn, time.time_ns())
    print("\n".join(lines))
    if errors:
        sys.exit("\n".join(errors))


if __name__ == "__main__":
    main()

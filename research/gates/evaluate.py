"""给一份策略源码打分：检查、编译、在训练段上回测、分段算夏普。

训练段是数据开头到锁箱之前。策略的规则是固定的，没有逐段重新拟合这一步，所以「分段」查的是
它在每一段行情里是不是都行：整段跑一次，用一个五分之一长的窗口逐日滑过去，各算夏普。
"""

import json
import tempfile
from dataclasses import dataclass, field
from datetime import date, timedelta
from pathlib import Path

import numpy as np

from research.data import colfile
from research.gates import params
from research.mcp_server.server import DAY_NS, REPO, Config
from research.registry import store

YEAR_DAYS = 365
START = date(2020, 1, 1)  # 训练段最早到这天：再往前只有零星几个品种


class StrategyFailed(Exception):
    """策略自己的问题（panic、死循环、目标仓位超限）。带着原文。"""


@dataclass(frozen=True)
class Run:
    result: dict
    daily: np.ndarray  # 每天的盈亏 ÷ 初始资金
    trades: np.ndarray  # 每笔交易的盈亏（美元，含手续费，不含资金费）
    end_ns: int  # 实际跑到哪一刻，最后一天的结束
    equity: dict  # 每分钟的权益：time_ns 和 equity（10^-8 美元）

    @property
    def last_day(self) -> int:
        """daily 最后一项是哪一天（1970 年起的天数）。"""
        return (self.end_ns - 1) // DAY_NS

    @property
    def sharpe(self) -> float:
        return sharpe(self.daily)

    @property
    def total(self) -> float:
        return self.result["metrics"]["total_return"]


def rules() -> dict:
    return json.loads((REPO / "config/research.json").read_text())["gates"]


def sharpe(daily: np.ndarray) -> float:
    """年化夏普。"""
    sd = daily.std(ddof=1) if len(daily) > 1 else 0.0
    return float(daily.mean() / sd * np.sqrt(YEAR_DAYS)) if sd > 0 else 0.0


def rolling_sharpe(daily: np.ndarray, window: int) -> np.ndarray:
    """窗口每次挪一天。直接切成五段的话，起点差几十天分数就能变 1，见 docs/notes/gates.md。"""
    w = np.lib.stride_tricks.sliding_window_view(daily, window)
    sd = w.std(axis=1, ddof=1)
    return np.divide(w.mean(axis=1), sd, out=np.zeros(len(w)), where=sd > 0) * np.sqrt(YEAR_DAYS)


def daily_returns(time_ns: np.ndarray, equity: np.ndarray, initial: float) -> np.ndarray:
    """每天的盈亏除以初始资金，不是除以当时的权益。

    仓位是按初始资金定的。除以权益的话，早年赚过钱的策略后面几年的盈亏会被稀释，
    几年的夏普就由头一两年说了算。所以这里的夏普和 result.json 里的不完全一样。
    """
    # 零点正好谁都没有行情时没有那个权益点，用之前最近的一个。漏掉的话天数会少一天，后面全错开
    midnights = np.arange(-(-time_ns[0] // DAY_NS) * DAY_NS, time_ns[-1], DAY_NS)
    at = np.searchsorted(time_ns, np.append(midnights, time_ns[-1]), side="right") - 1
    return np.diff(equity[at] / 1e8, prepend=initial) / initial


def trade_pnl(side_qty: np.ndarray, price: np.ndarray, fee: np.ndarray, last: float) -> list[float]:
    """一个品种的成交切成一笔笔交易：从空仓（或反手）开始，到空仓（或反手）结束，中间加减仓算同一笔。

    side_qty 是带正负号的整数数量（买为正），price 是每单位数量的美元价格。最后没平的按 last 计价。
    """
    out, position, cash = [], 0, 0.0
    for q, p, f in zip(side_qty.tolist(), price.tolist(), fee.tolist(), strict=True):
        if position and (position + q) * position < 0:  # 反手：先平掉旧的，剩下的算新的一笔
            closing = -position / q
            out.append(cash + position * p - f * closing)
            position, cash = position + q, -(position + q) * p - f * (1 - closing)
            continue
        position += q
        cash -= q * p + f
        if position == 0:
            out.append(cash)
            cash = 0.0
    if position:
        out.append(cash + position * last)
    return out


def backtest(cfg: Config, wasm: bytes, start: date, end: date, cost_mult: float = 1.0) -> Run:
    p = {"from": start.isoformat(), "to": end.isoformat(), "fee_mult": cost_mult, "slip_mult": cost_mult, "algo": "passive"}  # fmt: skip
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "strategy.wasm").write_bytes(wasm)
        code, stderr = cfg.run_backtest(cfg, out / "strategy.wasm", p, out)
        if code == 4:
            raise StrategyFailed(stderr.strip())
        if code not in (0, 3):
            raise RuntimeError(f"回测程序退出码 {code}：{stderr.strip()}")
        result = json.loads((out / "result.json").read_text())
        equity = colfile.read_dataset(out / "equity")
        fills = colfile.read_dataset(out / "fills")
    daily = daily_returns(equity["time_ns"], equity["equity"], float(result["equity"]["initial"]))
    info = {i["id"]: i for i in json.loads(cfg.refdata.read_text())["instruments"]}
    trades: list[float] = []
    for i in np.unique(fills["instrument_id"]).tolist():
        ref, mine = info[i], fills["instrument_id"] == i
        unit = 10.0 ** -(ref["price_exp"] + ref["qty_exp"])
        bars = cfg.data_dir / ref["venue"] / ref["symbol"] / "bars"
        # 几十个品种，每列几十 MB，只为取一个数：映射进来，不整列读
        t = np.memmap(bars / "open_time_ns.bin", dtype="<i8", mode="r")
        at = np.searchsorted(t, equity["time_ns"][-1]) - 1
        last = int(np.memmap(bars / "close.bin", dtype="<i8", mode="r")[at]) * unit
        trades += trade_pnl(
            (fills["side"] * fills["qty"])[mine], fills["price"][mine] * unit, fills["fee"][mine] / 1e8, last,
        )  # fmt: skip
    return Run(result, daily, np.array(trades), int(equity["time_ns"][-1]), equity)


def circuit_days(run: Run, limits: dict, leverage_bp: int = 10_000) -> list[float]:
    """每月 1 号 UTC 零点拿初始资金上线一次，第几天会被交易机的熔断锁住；一年里没碰到是 inf。

    规则和 libs/risk 的 realtime.cpp 一样：比当天第一个权益跌了 day_loss，或者比上线以来的最高点跌了 drawdown，
    刚好等于也算。run 是 1 倍杠杆的整段回测，上线后的权益是本金加上从那天起的盈亏，盈亏按仓位大小折算（oms.cpp 的 on_target）：
    仓位是初始资金乘杠杆，哪天上线都一样大；现货亏过钱以后只按剩下的权益下单，重新上线又是足额的，要放大回去。
    """
    t, equity = run.equity["time_ns"], run.equity["equity"]
    moved = np.flatnonzero(np.diff(equity))
    if not len(moved):
        return []
    capital = float(run.result["equity"]["initial"]) * 1e8
    # 从开始交易的下个月起。后面不满一年的月份不算，否则「没碰到」可能只是还没来得及碰到
    ends = (t[moved[0]], run.end_ns - YEAR_DAYS * DAY_NS)
    after, end = (np.datetime64(int(x), "ns").astype("datetime64[M]") + np.timedelta64(1, "M") for x in ends)  # fmt: skip
    out = []
    for start in np.arange(after, end).astype("datetime64[ns]").astype("i8"):
        a, b = np.searchsorted(t, [start, start + YEAR_DAYS * DAY_NS])
        size = leverage_bp / 10_000
        if "pool" in run.result:  # 只有现货的结果里有这一项
            size *= capital / min(capital, equity[a])
        own = capital + size * (equity[a:b] - equity[a])
        day = (t[a:b] - start) // DAY_NS
        opened, peak = own[np.searchsorted(day, day)], np.maximum.accumulate(own)
        hit = (opened - own >= limits["day_loss"] * opened) | (peak - own >= limits["drawdown"] * peak)  # fmt: skip
        out.append(float(day[hit.argmax()] + 1) if hit.any() else np.inf)
    return out


def circuit(run: Run, limits: dict, leverage_bp: int = 10_000) -> dict:
    """上线多久会被交易机的熔断锁住。回测里没有熔断，所以要告诉批准的人；只算和展示，不影响过不过门。"""
    days = sorted(circuit_days(run, limits, leverage_bp))
    out = {"leverage_bp": leverage_bp, "day_loss": limits["day_loss"], "drawdown": limits["drawdown"], "starts": len(days)}  # fmt: skip
    if not days:
        return out
    middle = days[(len(days) - 1) // 2]
    within = {f"within_{n}_days": round(float(np.mean(np.array(days) <= n)), 3) for n in (14, 60, YEAR_DAYS)}  # fmt: skip
    return out | {"median_day": None if middle == np.inf else int(middle)} | within


@dataclass
class Evaluation:
    """score 给搜索循环用：出错和看不出来的是 0，其余在 0 到 1 之间，0.5 对应 raw 为 0。
    raw 给人看，单位是夏普，可以是负的。"""

    score: float
    raw: float | None = None
    reason: str = ""  # 出错或 0 分的原因；编译和运行的报错是原文
    detail: dict = field(default_factory=dict)


def stuck(result: dict) -> str:
    """策略有没有一段时间动弹不得，那样的绩效不算数。

    换仓时新单先到、旧仓还没平，会被敞口上限拦几次，之后照常成交，不算。
    """
    t = result["trading"]
    if not t["ended_active"] or t["risk_reject_reasons"].get("reduce_only"):
        return f"中途被风控停成只许减仓，绩效不可信。总收益 {result['metrics']['total_return']:.1%}，拦单原因 {t['risk_reject_reasons']}"  # fmt: skip
    if n := result.get("pool", {}).get("impact_rejects"):
        return f"有 {n} 次单子太大，会把池内价格推过上限，被拒绝了"
    return ""


def grade_run(run: Run, source: str, r: dict) -> Evaluation:
    fills = run.result["trading"]["maker_fills"] + run.result["trading"]["taker_fills"]
    if why := stuck(run.result):
        return Evaluation(0.0, reason=why)
    if fills < r["min_fills"]:
        return Evaluation(0.0, reason=f"只成交了 {fills} 笔，至少要 {r['min_fills']} 笔")
    # 攒 K 线的那段没有仓位，不参加打分，也不能算进天数：否则把 warmup_bars 写得很大，就能只在末尾一小段上被打分
    live = run.daily[np.cumsum(run.daily != 0) > 0]
    if len(live) < r["min_days"]:
        return Evaluation(
            0.0, reason=f"真正开始交易以后只有 {len(live)} 天，至少要 {r['min_days']} 天"
        )
    base = float(np.quantile(rolling_sharpe(live, len(live) // r["folds"]), 0.25))
    volatility = float(run.daily.std(ddof=1) * np.sqrt(YEAR_DAYS))
    # 每笔再多付这么多成本，夏普会少多少。换手越高扣得越多。
    turnover = run.result["trading"]["turnover_per_year"] * r["extra_cost_bp"] * 1e-4 / volatility
    knobs = len(params.find(source)) + len(params.loose_numbers(source))
    raw = base - turnover - knobs * r["param_penalty"]
    return Evaluation(
        score=float(1 / (1 + np.exp(-raw))), raw=raw,
        detail={
            "lower_quartile": round(base, 3),
            "folds": [round(sharpe(x), 3) for x in np.array_split(live, r["folds"])], "turnover_penalty": round(turnover, 3), "params": knobs,
            "sharpe": round(run.sharpe, 3), "total_return": run.total,
            "max_drawdown": run.result["metrics"]["max_drawdown"], "fills": fills, "days": len(live),
        },
    )  # fmt: skip


def _day(ns: int) -> date:
    return np.datetime64(int(ns), "ns").astype("datetime64[D]").item()


def data_range(cfg: Config) -> tuple[date, date]:
    """行情的第一天和最后一天的后一天，所有品种合起来看。各品种长短不同，回测程序会自己截。"""
    files = cfg.data_dir.glob("*/*/bars/open_time_ns.bin")
    ends = [np.memmap(f, dtype="<i8", mode="r")[[0, -1]] for f in files]
    if not ends:
        raise RuntimeError(f"{cfg.data_dir} 下面没有行情")
    return _day(min(e[0] for e in ends)), _day(max(e[1] for e in ends)) + timedelta(days=1)


def train_range(cfg: Config) -> tuple[date, date]:
    """从数据的起点到锁箱之前。一个策略的品种上市更晚，天数从它自己的第一根 K 线算。"""
    return max(START, data_range(cfg)[0]), cfg.lockbox_start


def evaluate(cfg: Config, conn, source: str, origin: dict | None = None) -> Evaluation:
    """入库、编译、回测、打分。候选自己的任何问题都返回 0 分和报错原文，不抛异常；环境的问题照常抛。"""
    row = store.submit(conn, source, origin, build=cfg.build)
    if row["status"] == "rejected":
        return Evaluation(0.0, reason=f"{row['reject_kind']}：{row['reject_detail']}")
    try:
        run = backtest(cfg, store.wasm(conn, row["id"]), *train_range(cfg))
    except StrategyFailed as e:
        return Evaluation(0.0, reason=str(e))
    out = grade_run(run, source, rules())
    out.detail["candidate_id"] = row["id"]
    return out

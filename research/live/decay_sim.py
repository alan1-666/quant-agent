"""衰减规则的误降率和发现速度：用随机数模拟，只出数字，不碰数据库，也不改规则。

    python -m research.live.decay_sim              # 约一分钟，种子固定，每次结果一样

规则本身直接用 decay.py 的函数和常量，这里只多三个旋钮：分位、要连续几天低于界线才降、总回撤除以什么。
总回撤那一条（超过回测最大回撤的 1.5 倍）是止损，哪种规则都当天就降，不等连续。

一个模拟策略 = 一段回测 + 一段实盘，每天的收益独立，来自同一个分布。没变差的，两段的真实夏普相同；
变差的，实盘先正常跑 60 天，之后真实夏普掉下来，从掉下来那天开始数。
"""

import argparse
from collections.abc import Callable

import numpy as np

from research.gates.evaluate import YEAR_DAYS, rolling_sharpe
from research.live.decay import DRAWDOWN_MULT, QUANTILE, WINDOW, drawdown, rolling_drawdown

RULES = {  # 名字 → （分位，0 是不查这两条；连续几天；总回撤除以什么）
    "现在的：5% 分位，当天就降": (QUANTILE, 1, "峰值"),
    "5% 分位，连续 3 天": (QUANTILE, 3, "峰值"),
    "5% 分位，连续 5 天": (QUANTILE, 5, "峰值"),
    "1% 分位，当天就降": (0.01, 1, "峰值"),
    "1% 分位，连续 3 天": (0.01, 3, "峰值"),
    "1% 分位，连续 5 天": (0.01, 5, "峰值"),
    # 下面几种是拆开看总回撤那一条。资金固定、盈亏累加，回测跑了六年，峰值已经涨到本金的好几倍，
    # 同样亏一笔，算成百分比就小。实盘刚开始，峰值就是本金。拿两个百分比直接比，对实盘偏严
    "只留总回撤那一条": (0.0, 1, "峰值"),
    "只留总回撤那一条，改成除以本金": (0.0, 1, "本金"),
    "5% 分位，连续 5 天，总回撤除以本金": (QUANTILE, 5, "本金"),
    "1% 分位，当天就降，总回撤除以本金": (0.01, 1, "本金"),
}
TESTED_DAYS = 2300  # 训练区间 2020-01 到锁箱之前，约 6.3 年
YEAR = int(YEAR_DAYS)
DAILY_VOL = 0.02  # 年化约 38%，和种子策略差不多
GOOD = 1.5
HORIZON = 5 * YEAR  # 变差以后最多看这么久，够长才不会把「还没发现」漏掉


def alarm_days(live: np.ndarray, tested: np.ndarray, rules: dict) -> dict[str, int | None]:
    """每种规则在哪一天收盘后第一次要降（从 1 数起），没有就是 None。"""
    n = len(live)
    curve, curve_tested = (1 + np.pad(np.cumsum(x), (1, 0)) for x in (live, tested))
    peak = np.maximum.accumulate(curve)
    lost = (curve_tested - np.maximum.accumulate(curve_tested)).min()
    stop = {
        "峰值": (curve / peak - 1)[1:] < drawdown(tested) * DRAWDOWN_MULT,
        "本金": (curve - peak)[1:] < lost * DRAWDOWN_MULT,
    }
    stats = [(f(live, WINDOW), f(tested, WINDOW)) for f in (rolling_sharpe, rolling_drawdown)]
    out = {}
    for name, (quantile, days, base) in rules.items():
        below = np.zeros(n, dtype=bool)
        for mine, dist in stats:
            floor = np.quantile(dist, quantile) if quantile else -np.inf
            below[WINDOW - 1 :] |= mine < floor
        run = np.convolve(below, np.ones(days, dtype=int))[:n] == days
        hit = np.flatnonzero(stop[base] | run)
        out[name] = int(hit[0]) + 1 if len(hit) else None
    return out


def simulate(draw: Callable, runs: int, live_sharpe: list[tuple[int, float]], seed: int) -> dict:
    """live_sharpe 是实盘的各段（天数，真实夏普）。返回 规则 → 每次模拟第一次要降的日子。"""
    rng = np.random.default_rng(seed)
    out = {name: [] for name in RULES}

    def daily(days: int, sharpe: float) -> np.ndarray:
        return DAILY_VOL * (draw(rng, days) + sharpe / np.sqrt(YEAR_DAYS))

    for _ in range(runs):
        tested = daily(TESTED_DAYS, GOOD)
        live = np.concatenate([daily(*part) for part in live_sharpe])
        for name, day in alarm_days(live, tested, RULES).items():
            out[name].append(day)
    return out


def detect(draw: Callable, runs: int, sharpe: float) -> dict[str, list[int]]:
    """实盘正常跑 60 天以后，真实夏普掉到 sharpe。规则 → 每次模拟从掉下来那天数起，第几天发现。"""
    found = simulate(draw, runs, [(WINDOW, GOOD), (HORIZON, sharpe)], seed=2)
    # 变差之前就误降的不算「发现」；到最后也没发现的按看完的天数记，只会把平均数压低
    return {name: [(d or WINDOW + HORIZON) - WINDOW for d in days if not d or d > WINDOW] for name, days in found.items()}  # fmt: skip


DRAWS = {
    "正态分布": lambda rng, n: rng.standard_normal(n),
    # 自由度 4 的 t 分布，尾巴厚得多：偶尔一天的涨跌是平时的五六倍。除以 √2 让标准差还是 1
    "厚尾（t 分布，自由度 4）": lambda rng, n: rng.standard_t(4, n) / np.sqrt(2),
}


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--runs", type=int, default=2000)
    runs = p.parse_args().runs
    for label, draw in DRAWS.items():
        same = simulate(draw, runs, [(YEAR, GOOD)], seed=1)
        worse = [detect(draw, runs, s) for s in (0.0, -1.0)]
        print(f"\n{label}，每格 {runs} 次\n")
        print("| 规则 | 没变差，一年内误降 | 夏普 1.5 → 0：平均 / 中位 | 1.5 → −1：平均 / 中位 |")
        print("|---|---|---|---|")
        for name in RULES:
            cells = [f"{np.mean([d is not None for d in same[name]]):.0%}"]
            cells += [f"{np.mean(w[name]):.0f} / {np.median(w[name]):.0f} 天" for w in worse]
            print(f"| {name} | {' | '.join(cells)} |")


if __name__ == "__main__":
    main()

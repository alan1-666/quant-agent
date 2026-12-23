"""参考策略对不对：照着想法的原话，用 numpy 再独立写一遍，和 Rust 参考策略逐根核对。

这里故意不照抄 Rust 的写法：整段历史一次算完，数组按时间从旧到新。
"""

import re
import shutil

import numpy as np
import pytest

from agent.evals import grade
from research.data import colfile

DAY = 86_400_000_000_000
HOUR = DAY // 24


class Bars:
    """一个品种合成好的 K 线，从旧到新。"""

    def __init__(self, symbol: str, minutes: int):
        d = colfile.read_dataset(grade.DATA / "binance_um" / symbol / "bars")
        f = colfile.read_dataset(grade.DATA / "binance_um" / symbol / "funding")
        t = d["open_time_ns"]
        lo, hi = (np.datetime64(x, "ns").astype("i8") for x in (grade.FROM, grade.TO))
        keep = (t >= lo) & (t < hi)
        o, h, low, c = (
            d[k][keep].reshape(-1, minutes) / 100.0 for k in ("open", "high", "low", "close")
        )
        self.o, self.h, self.l, self.c = o[:, 0], h.max(1), low.min(1), c[:, -1]
        self.v = d["volume"][keep].reshape(-1, minutes).sum(1)
        self.t = t[keep].reshape(-1, minutes)[:, -1] + 60_000_000_000  # 收盘时刻
        i = np.searchsorted(f["funding_time_ns"], self.t, side="right") - 1
        first = np.searchsorted(f["funding_time_ns"], lo)  # 开始之前的费率策略看不到
        self.funding = np.where(i >= first, f["rate"][i] / 1e8, 0.0)

    def tr(self):
        prev = np.r_[np.nan, self.c[:-1]]
        return np.maximum(self.h, prev) - np.minimum(self.l, prev)


def ago(x, n):
    return np.r_[np.full(n, np.nan), x[:-n]]


def roll(x, n, fn):
    """每一根往回数 n 根（含自己）的统计量，不够 n 根是 nan。"""
    w = np.lib.stride_tricks.sliding_window_view(x, n)
    return np.r_[np.full(n - 1, np.nan), fn(w, axis=1)]


def std(w, axis):
    return np.std(w, axis=axis, ddof=1)


def logret(c):
    return np.r_[np.nan, np.diff(np.log(c))]


def sign(cond):
    return np.where(cond, 1.0, -1.0)


def replay(n, start, step):
    """有记忆的策略：从第 start 根起逐根调用 step(i, 上一次的仓位)。"""
    w, out = 0.0, np.zeros(n)
    for i in range(start, n):
        w = out[i] = step(i, w)
    return out


def reversion(low, high, back_up, back_down):
    """低于下限做多、高于上限做空，回到中间平仓。四个条件都是整列的布尔。"""

    def step(i, w):
        if low[i]:
            return 1.0
        if high[i]:
            return -1.0
        return 0.0 if (w > 0 and back_up[i]) or (w < 0 and back_down[i]) else w

    return step


def donchian(b, _):
    hi, lo = ago(roll(b.h, 48, np.max), 1), ago(roll(b.l, 48, np.min), 1)
    return replay(len(b.c), 48, lambda i, w: 1.0 if b.c[i] > hi[i] else -1.0 if b.c[i] < lo[i] else w)  # fmt: skip


def rsi(b, _):
    d = np.r_[np.nan, np.diff(b.c)]
    gain, loss = roll(np.maximum(d, 0), 14, np.sum), roll(np.maximum(-d, 0), 14, np.sum)
    r = 100 * gain / (gain + loss)
    return replay(len(b.c), 14, reversion(r < 30, r > 70, r >= 50, r <= 50))


def bollinger(b, _):
    m, s = roll(b.c, 20, np.mean), roll(b.c, 20, std)
    return replay(len(b.c), 19, reversion(b.c < m - 2 * s, b.c > m + 2 * s, b.c >= m, b.c <= m))


def relative(b, e):
    x, y = b.c / ago(b.c, 14), e.c / ago(e.c, 14)
    w = 0.5 * np.sign(x - y)
    return w, -w


def zscore(b, e):
    r = np.log(e.c / b.c)
    z = (r - roll(r, 168, np.mean)) / roll(r, 168, std)
    w = replay(len(r), 167, lambda i, w: 0.5 if z[i] > 2 else -0.5 if z[i] < -2 else 0.0 if abs(z[i]) < 0.5 else w)  # fmt: skip
    return w, -w


def dual(b, e):
    x, y = b.c / ago(b.c, 30), e.c / ago(e.c, 30)
    return (x >= y) & (x > 1), (y > x) & (y > 1)


def trailing(b, _):
    atr, hi = roll(b.tr(), 14, np.mean), ago(roll(b.h, 30, np.max), 1)
    entry = [0]

    def step(i, w):
        if w:
            return float(b.c[i] >= b.c[entry[0] : i + 1].max() - 3 * atr[i])
        entry[0] = i
        return float(b.c[i] > hi[i])

    return replay(len(b.c), 30, step)


def volume_spike(b, _):
    hit = (b.v > 3 * ago(roll(b.v, 24, np.mean), 1)) & (b.c > b.o)
    return roll(np.r_[np.zeros(11), hit], 12, np.max)[11:]  # 最近 12 根里出现过


def quiet(b, _):
    r = (b.h - b.l) / b.c
    on = roll(r, 5, np.mean) < 0.8 * roll(r, 20, np.mean)
    return on * sign(b.c > ago(b.c, 20))


def streak(b, _):
    d = np.sign(np.r_[np.nan, np.diff(b.c)])
    return -(roll(d, 3, np.sum) == 3).astype(float) + (roll(d, 3, np.sum) == -3)


def macd(b, _):
    def ema_weights(n, k):
        a = 2 / (k + 1)
        w = a * (1 - a) ** np.arange(n)
        w[-1] = (1 - a) ** (n - 1)  # 最早一根是初值
        return w  # 下标 0 是最新

    out = np.zeros(len(b.c))
    impulse = ema_weights(200, 9)
    impulse[-1] = 0.0  # DEA 的初值是 0
    win = np.lib.stride_tricks.sliding_window_view(b.c, 200)
    dif = {}
    for age in range(199):  # 窗口里第 age 根（从新往旧数）时的 DIF
        part = win[:, : 200 - age][:, ::-1]
        dif[age] = part @ (ema_weights(200 - age, 12) - ema_weights(200 - age, 26))
    dea = sum(impulse[a] * dif[a] for a in dif)
    out[199:] = sign(dif[0] > dea)
    return out


def range_position(b, _):
    hi, lo = roll(b.h, 72, np.max), roll(b.l, 72, np.min)
    return 1 - 2 * (b.c - lo) / (hi - lo)


def half_day(b, _):
    hour = b.t // HOUR % 24
    noon = sign(b.c > ago(b.c, 12))
    last_noon = np.maximum.accumulate(np.where(hour == 12, np.arange(len(hour)), 0))
    return np.where((hour >= 12) & (last_noon >= 12), noon[last_noon], 0.0)


def keltner(b, _):
    m, atr = roll(b.c, 20, np.mean), roll(b.tr(), 20, np.mean)
    step = reversion(b.c > m + 2 * atr, b.c < m - 2 * atr, b.c <= m, b.c >= m)
    return replay(len(b.c), 20, step)


def lead(b, _):
    r = b.c / ago(b.c, 1) - 1
    hit = np.where(np.abs(r) > 0.005, np.arange(len(r)), -99)
    last = np.maximum.accumulate(hit)
    return np.where(np.arange(len(r)) - last < 4, np.sign(r[np.maximum(last, 0)]), 0.0)


def inverse_vol(b, e):
    x, y = (1 / roll(logret(k.c), 30, std) for k in (b, e))
    return x / (x + y), y / (x + y)


def dip(b, _):
    left = b.c / roll(b.c, 60, np.max)
    return np.select([np.isnan(left), 1 - left >= 0.2, 1 - left >= 0.1], [0, 1, 0.5], 0.0)


def regime(b, _):
    r = logret(b.c)
    return sign(r > 0) * sign(roll(r, 10, std) <= roll(r, 60, std))


def stop_loss(b, _):
    up = b.c > ago(b.c, 42)
    state = {"entry": None, "blocked": False}

    def step(i, w):
        if not up[i]:
            state["blocked"] = False
            return 0.0
        if w and b.c[i] <= 0.95 * state["entry"]:
            state["blocked"] = True
            return 0.0
        if not w and not state["blocked"]:
            state["entry"] = b.c[i]
            return 1.0
        return w

    return replay(len(b.c), 42, step)


def efficiency(b, _):
    net = b.c - ago(b.c, 30)
    path = roll(np.abs(np.r_[np.nan, np.diff(b.c)]), 30, np.sum)
    return np.where(np.abs(net) / path > 0.3, np.sign(net), 0.0)


TWINS = {
    "tsmom-28d": lambda b, _: sign(b.c > ago(b.c, 28)),
    "ma-cross": lambda b, _: roll(b.c, 20, np.mean) > roll(b.c, 100, np.mean),
    "donchian-breakout": donchian,
    "rsi-reversal": rsi,
    "bollinger-reversion": bollinger,
    "vol-target-long": lambda b, _: np.minimum(1, 0.02 / roll(logret(b.c), 30, std)),
    "funding-contrarian": lambda b, _: -1.0 * (b.funding > 1e-4) + (b.funding < 0),
    "late-utc-hours": lambda b, _: np.isin(b.t % DAY // HOUR, (21, 22)),
    "weekday-long": lambda b, _: np.is_busday(b.t.astype("M8[ns]").astype("M8[D]")),
    "relative-strength-pair": relative,
    "ratio-zscore": zscore,
    "dual-momentum": dual,
    "atr-trailing-stop": trailing,
    "volume-spike": volume_spike,
    "quiet-trend": quiet,
    "three-day-streak": streak,
    "macd": macd,
    "two-step-trend": lambda b, _: np.where(
        b.c > roll(b.c, 50, np.mean), 1, 0.5 * (b.c > roll(b.c, 150, np.mean))
    ),  # fmt: skip
    "multi-horizon": lambda b, _: sum(sign(b.c > ago(b.c, n)) for n in (7, 30, 90)) / 3,
    "range-position": range_position,
    "half-day-momentum": half_day,
    "keltner-breakout": keltner,
    "btc-leads-eth": lead,
    "inverse-vol-weights": inverse_vol,
    "buy-the-dip": dip,
    "momentum-funding-filter": lambda b, _: (b.c > ago(b.c, 84)) & (b.funding <= 1e-4),
    "vol-regime-switch": regime,
    "equal-weight-hold": lambda b, e: (np.full(len(b.c), 0.5), np.full(len(e.c), 0.5)),
    "momentum-stop-loss": stop_loss,
    "efficiency-ratio": efficiency,
}
IDEAS = {i["id"]: i for i in grade.load_ideas()}
SYMBOLS = {1: "BTCUSDT", 2: "ETHUSDT"}


def test_every_idea_has_a_twin_and_a_third_is_held_out():
    assert TWINS.keys() == IDEAS.keys() and len(IDEAS) == 30
    assert sum(i.get("holdout", False) for i in IDEAS.values()) == 10


@pytest.mark.skipif(
    not grade.BACKTEST.exists() or not (grade.DATA / "binance_um").exists() or not shutil.which("cargo"),
    reason="需要编好的回测程序、本机行情和 Rust 工具链",
)  # fmt: skip
@pytest.mark.parametrize("name", IDEAS)
def test_reference_strategy_matches_the_independent_version(name):
    idea = IDEAS[name]
    bars = [Bars(SYMBOLS[i], idea["minutes"]) for i in idea["ids"]]
    want = TWINS[name](bars[0], bars[-1])
    if not isinstance(want, tuple):
        # 单品种，或者 btc-leads-eth 这种只交易最后一个品种的
        want = (want,) if len(bars) == 1 else (np.zeros(len(want)), want)
    got = grade.reference_targets(name)
    for i, w, b in zip(idea["ids"], want, bars, strict=True):
        w = np.asarray(w, dtype=float).copy()
        w[: idea["warmup"] - 1] = 0.0  # 攒够回看根数之前，策略不会被调用
        np.testing.assert_allclose(got.at(i, b.t), w, atol=1e-9, err_msg=f"{name} 品种 {i}")


T0 = int(np.datetime64(grade.COMPARE_FROM, "ns").astype("i8"))


def steps(*pairs):
    ts, weight = zip(*pairs, strict=True)
    return grade.Targets({1: (T0 + np.array(ts), np.array(weight))}, T0 - 50, T0 + 100)


def test_overlap_by_hand():
    full = steps((0, 1.0))
    assert grade.overlap(full, full) == 1.0
    assert grade.overlap(full, steps((0, -1.0))) == 0.0
    assert grade.overlap(full, steps((0, 0.0))) == 0.0
    assert grade.overlap(full, steps((0, 0.5))) == pytest.approx(1 - 0.5 / 1.5)
    assert grade.overlap(full, steps((10, 1.0))) == pytest.approx(1 - 10 / 190)  # 晚了一成
    assert grade.overlap(full, steps((-40, -1.0), (0, 1.0))) == 1.0  # 开头攒 K 线那段不算
    other = grade.Targets({2: full.steps[1]}, T0, T0 + 100)
    assert grade.overlap(full, other) == 0.0  # 品种弄错了
    flat = grade.Targets({}, T0, T0 + 100)
    assert grade.overlap(flat, flat) == 1.0


@pytest.mark.skipif(not shutil.which("cargo"), reason="需要 Rust 工具链")
def test_the_skill_example_and_every_reference_compile():
    text = (grade.REPO / "agent/skills/strategy-research/SKILL.md").read_text()
    (example,) = re.findall(r"```rust\n(.*?)```", text, re.S)
    for source in (example, *map(grade.reference_source, IDEAS.values())):
        r = grade.compiled(source)
        assert r.wasm, r.detail

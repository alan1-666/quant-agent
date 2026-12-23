"""第一批策略：照 docs/research/batch-01.md 的规则用 numpy 再写一遍，和 Rust 逐根核对。"""

import shutil

import numpy as np
import pytest
from test_ideas import Bars, ago, logret, roll, std

from agent.evals import grade
from research.gates import params

SOURCES = {p.stem: p.read_text() for p in sorted((grade.REPO / "research/batch01").glob("*.rs"))}


def held(signal, n, start):
    """信号出现后持有 n 根，期间再出现就重新数。start 之前策略还没被调用。"""
    s = signal.copy()
    s[:start] = False
    last = np.maximum.accumulate(np.where(s, np.arange(len(s)), -(10**6)))
    return np.arange(len(s)) - last < n


def trend(b):
    up = np.mean([b.c > ago(b.c, n) for n in (10, 20, 40, 80)], axis=0)
    w = 0.5 * up * np.minimum(1, 0.02 / roll(logret(b.c), 30, std))
    return np.floor(w / 0.05 + 0.5) * 0.05


def calm(b):
    r = logret(b.c)
    return 0.5 * (roll(r, 10, std) < roll(r, 60, std))


def is_panic(b):
    r = logret(b.c)
    return (r < -2 * ago(roll(r, 30, std), 1)) & (b.v > 1.5 * ago(roll(b.v, 30, np.mean), 1))


def is_pullback(b):
    r = logret(b.c)
    return (b.c > roll(b.c, 100, np.mean)) & (np.log(b.c / ago(b.c, 3)) < -np.sqrt(3) * roll(r, 30, std))  # fmt: skip


def funding_mean(b, n, start):
    f = b.funding.copy()
    f[:start] = np.nan  # 策略从第 start 根才开始记
    return roll(f, n, np.mean)


def trend_cool(b):
    m = funding_mean(b, 7, 80)
    w = np.lib.stride_tricks.sliding_window_view(m, 90)
    below = np.r_[np.full(89, np.nan), np.where(np.isnan(w[:, 0]), np.nan, (w < w[:, -1:]).mean(1))]
    return np.where(below <= 0.8, trend(b), 0.0)


def squeeze(b):
    r = logret(b.c)
    tight = ago(roll(r, 10, std), 1) < 0.7 * ago(roll(r, 60, std), 1)
    up, down = b.c > ago(roll(b.h, 10, np.max), 1), b.c < ago(roll(b.l, 10, np.min), 1)
    hit = tight & (up | down)
    hit[:61] = False
    last = np.maximum.accumulate(np.where(hit, np.arange(len(hit)), 0))
    return np.where(held(hit, 10, 61), np.where(up[last], 0.5, -0.5), 0.0)


def spread(b, e):
    gap = funding_mean(b, 7, 0) - funding_mean(e, 7, 0)
    w = np.where(np.abs(gap) > 0.00003, 0.5 * np.sign(gap), 0.0)
    return -w, w


def catchup(b, e):
    zb, ze = (logret(x.c) / ago(roll(logret(x.c), 30, std), 1) for x in (b, e))
    hit = (np.abs(zb) > 1.5) & (ze * np.sign(zb) < 0.5 * np.abs(zb))
    last = np.maximum.accumulate(np.where(hit, np.arange(len(hit)), 0))
    w = np.where(held(hit, 3, 31), 0.5 * np.sign(zb[last]), 0.0)
    return -w, w


def each(fn):
    return lambda b, e: (fn(b), fn(e))


TWINS = {  # 名字：（独立实现，第几根开始被调用）
    "trend-long": (each(trend), 80),
    "trend-cool": (each(trend_cool), 80),
    "funding-washout": (each(lambda b: 0.5 * held(funding_mean(b, 3, 0) < 0, 7, 0)), 0),
    "funding-spread": (spread, 0),
    "calm-long": (each(calm), 60),
    "squeeze-breakout": (each(squeeze), 61),
    "panic-rebound": (each(lambda b: 0.5 * held(is_panic(b), 3, 31)), 31),
    "pullback": (each(lambda b: 0.5 * held(is_pullback(b), 5, 99)), 99),
    "eth-catchup": (catchup, 31),
    "combo": (
        each(lambda b: (trend(b) + calm(b) + 0.5 * held(is_panic(b), 3, 99) + 0.5 * held(is_pullback(b), 5, 99)) / 4),
        99,
    ),
}  # fmt: skip


def test_every_number_can_be_perturbed():
    assert SOURCES.keys() == TWINS.keys()
    for name, source in SOURCES.items():
        assert params.loose_numbers(source) == [], name
        assert params.find(source), name


@pytest.mark.skipif(
    not grade.BACKTEST.exists() or not (grade.DATA / "binance_um").exists() or not shutil.which("cargo"),
    reason="需要编好的回测程序、本机行情和 Rust 工具链",
)  # fmt: skip
@pytest.mark.parametrize("name", TWINS)
def test_strategy_matches_the_written_rules(name):
    built = grade.compiled(SOURCES[name])
    assert built.wasm, built.detail
    got = grade.run_targets(built.wasm)
    bars = Bars("BTCUSDT", 1440), Bars("ETHUSDT", 1440)
    fn, start = TWINS[name]
    for i, want in enumerate(fn(*bars)):
        want = np.nan_to_num(np.asarray(want, dtype=float)).copy()
        want[:start] = 0.0
        np.testing.assert_allclose(got.at(i + 1, bars[i].t), want, atol=1e-9, err_msg=f"{name} 品种 {i + 1}")  # fmt: skip
        assert np.abs(want).sum() > 0, "从来没开过仓，等于没核对"

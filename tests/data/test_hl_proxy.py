import numpy as np
import pytest

from research.data import hl_proxy


def test_a_constant_basis_costs_nothing_but_a_moving_one_does():
    b = np.array([100.0, 101, 99, 102, 103, 101])
    same = hl_proxy.compare(b * 1.0005, b, 1)
    assert same["median"] == pytest.approx(5)
    assert same["corr"] == pytest.approx(1)
    assert same["held_p99"] == pytest.approx(0, abs=1e-6)  # 价差不变，持仓的盈亏没有误差

    moving = b * np.array([1.0, 1.001, 1.0, 1.001, 1.0, 1.001])
    assert hl_proxy.compare(moving, b, 1)["held_p99"] == pytest.approx(10)


def test_momentum_uses_the_past_to_trade_the_future():
    price = np.array([100.0, 101, 102, 101, 100])
    side, pnl = hl_proxy.momentum(price, price, 2)
    assert side.tolist() == [1, 1, -1, -1]
    # 第 2 根收盘做多，赚 101→102；再做多，亏 102→101；做空，赚 101→100
    assert pnl == pytest.approx(np.log(102 / 101) + np.log(101 / 102) - np.log(100 / 101))


def test_thresholds():
    good = {"corr": 0.9995, "held_std": 4.6}
    stats = {"1m": {"corr": 0.98, "held_std": 9}, "1h": good, "4h": good, "1d": good}
    assert hl_proxy.problems(stats) == []  # 1 分钟线不参与判断
    assert len(hl_proxy.problems({**stats, "1h": {"corr": 0.998, "held_std": 7}})) == 2
    assert len(hl_proxy.problems({**stats, "1d": {**good, "held_std": float("nan")}})) == 1

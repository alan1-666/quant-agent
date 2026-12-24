import json

import httpx
import numpy as np
import polars as pl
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


def test_volume_ratio_and_correlation():
    b = np.array([10.0, 20, 40, 80, 160])
    same = hl_proxy.volumes(b * 0.1, b)  # 永远是十分之一：比例不动，相关是 1
    assert [same[k] for k in ("median", "p05", "p95", "corr")] == pytest.approx([0.1, 0.1, 0.1, 1])

    # 有一边没成交的不算比例，也不能算出无穷大
    quiet = hl_proxy.volumes(np.array([1.0, 0, 4, 8, 16]), np.array([10.0, 20, 40, 80, 0]))
    assert [quiet[k] for k in ("median", "p95", "corr")] == pytest.approx([0.1, 0.1, 1])

    # 此消彼长：比例忽高忽低，相关是负的
    against = hl_proxy.volumes(b[::-1], b)
    assert against["corr"] == pytest.approx(-1)
    assert against["p95"] / against["p05"] > 100


def test_the_report_has_volumes_and_says_when_minutes_were_not_measured(tmp_path, monkeypatch, capsys):  # fmt: skip
    day = 86_400_000
    now = 1_797_724_800_000
    price = {t: 45_000 + (t // 3_600_000) % 7 * 10 for t in range(now - 40 * day, now, 60_000)}

    def busy(t):  # 有的时候成交多，有的时候少，两家一样
        return 1 + t // 60_000 % 7

    def reply(request):
        if request.method == "POST":
            q = json.loads(request.content)["req"]
            step, start = hl_proxy.MS[q["interval"]], max(q["startTime"], now - 40 * day)
            return httpx.Response(200, json=[{"t": t, "T": t + step - 1, "c": f"{price[t]}", "v": f"{2.5 * busy(t)}"} for t in range(start, now, step)])  # fmt: skip
        q = request.url.params
        step, start = hl_proxy.MS[q["interval"]], int(q["startTime"])
        rows = [[t, "0", "0", "0", f"{price[t]}", f"{50 * busy(t)}"] for t in range(-(-start // step) * step, int(q["endTime"]) + 1, step)]  # fmt: skip
        return httpx.Response(200, json=rows[: int(q["limit"])])

    real = httpx.Client
    monkeypatch.setattr(hl_proxy.httpx, "Client", lambda **kw: real(transport=httpx.MockTransport(reply)))  # fmt: skip
    monkeypatch.setattr(hl_proxy.time, "time", lambda: now / 1000)
    argv = ["--coin", "BTC", "--root", str(tmp_path)]
    hl_proxy.main(argv)
    out = capsys.readouterr().out
    assert "1 分钟线没有比：本机没有录制" in out
    assert out.count("| 0.050 | 0.050～0.050 | 1.00 |") == 3  # 1 小时、4 小时、日线

    folder = tmp_path / "lake/hyperliquid/klines_1m/BTC"
    folder.mkdir(parents=True)
    times = list(range(now - 3 * day, now, 60_000))
    pl.DataFrame({"open_time_ms": times, "close": [f"{price[t]}" for t in times], "volume": [f"{5 * busy(t)}" for t in times]}).write_parquet(folder / "x.parquet")  # fmt: skip
    hl_proxy.main(argv)
    out = capsys.readouterr().out
    assert "没有比" not in out and "| 0.100 | 0.100～0.100 | 1.00 |" in out

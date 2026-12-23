"""造一份多币种行情：有人中途上线、下线又回来，有人缺几个小时、缺收盘那一分钟。

每小时只留最后一分钟那一根，够合成日线，几十个币一年多也只有几十 MB。回测把别的分钟当成短暂缺数据。
"""

import json
from pathlib import Path

import numpy as np

from research.data import colfile

HOUR = 3_600_000_000_000
DAY = 24 * HOUR
MINUTE = 60_000_000_000
START = "2024-01-01"
DAYS = 480
IDS = [1, 2, *range(6, 65)]


def write(root: Path, seed: int = 7, trend: float = 0.0) -> Path:
    """trend 越大，强的越容易接着强。返回列文件的根目录，refdata.json 在它旁边。"""
    rng = np.random.default_rng(seed)
    t0 = int(np.datetime64(START, "ns").astype("i8"))
    hours = np.arange(DAYS * 24)
    close_time = t0 + (hours + 1) * HOUR
    market = rng.normal(0, 0.004, len(hours))
    refdata = []
    for k, i in enumerate(IDS):
        symbol = f"C{i:02d}USDT"
        vol = rng.uniform(0.003, 0.015)
        drift = np.zeros(DAYS)  # 每个币的强弱慢慢变，动量才有东西可抓
        for d in range(1, DAYS):
            drift[d] = 0.95 * drift[d - 1] + rng.normal(0, 0.2)
        r = rng.uniform(0.3, 1.7) * market + rng.normal(0, vol, len(hours)) + trend * vol * np.repeat(drift, 24)  # fmt: skip
        price = np.exp(np.cumsum(r) + rng.uniform(1, 5))
        keep = np.zeros(len(hours), dtype=bool)
        if k < 6:
            keep[:] = True  # 一直在的
        else:
            a = int(rng.integers(0, DAYS - 150))
            keep[a * 24 : (a + int(rng.integers(90, 400))) * 24] = True
        if k % 5 == 3:  # 离开一个月再回来
            a = int(rng.integers(150, 300))
            keep[a * 24 : (a + 30) * 24] = False
        if k % 6 == 4:  # 半天里上线、下线
            on = np.flatnonzero(keep)
            keep[on[0] : on[0] + 9] = False
            keep[on[-1] - 6 : on[-1] + 1] = False
        for _ in range(3):  # 缺几个小时，收盘那根还在
            a = int(rng.integers(10, DAYS - 10)) * 24
            keep[a + 3 : a + 9] = False
        if k % 4 == 1:  # 缺了收盘那一分钟：这天没有日线，要重新攒
            keep[int(rng.integers(100, DAYS - 10)) * 24 + 23] = False
        if k % 7 == 5:  # 断开 21 个小时，跨过零点，还不算下线
            a = int(rng.integers(100, DAYS - 10)) * 24
            keep[a + 12 : a + 32] = False
        keep[200 * 24 + 23] = False  # 有一天谁都没有收盘那根
        close = np.maximum(np.round(price * 1e6), 1).astype("<i8")
        open_ = np.r_[close[0], close[:-1]]
        wiggle = 1 + np.abs(rng.normal(0, 0.002, len(hours)))
        high = np.round(np.maximum(open_, close) * wiggle).astype("<i8")
        low = np.maximum(np.round(np.minimum(open_, close) / wiggle), 1).astype("<i8")
        volume = np.exp(rng.normal(8, 1, len(hours)) + 0.5 * np.repeat(rng.normal(0, 1, DAYS), 24))
        columns = {"open_time_ns": close_time - MINUTE, "open": open_, "high": high, "low": low, "close": close}  # fmt: skip
        folder = root / "col/binance_um" / symbol
        colfile.write_dataset(folder / "bars", {**{c: v[keep] for c, v in columns.items()}, "volume": volume[keep]})  # fmt: skip
        every = 4 if k % 9 == 7 else 8
        ft = np.arange(t0, t0 + DAYS * DAY, every * HOUR)
        # 真实数据里很多币长期是默认的 0.0001，同分很常见
        rate = np.where(rng.random(len(ft)) < 0.8, 10_000, rng.integers(-30_000, 60_000, len(ft)))
        if k % 3:
            rate[: len(ft) // 2] = 10_000
        at = np.maximum(np.searchsorted(close_time, ft, side="right") - 1, 0)
        colfile.write_dataset(folder / "funding", {"funding_time_ns": ft, "rate": rate.astype("<i8"), "price": close[at]})  # fmt: skip
        refdata.append({
            "id": i, "venue": "binance_um", "kind": "perp", "symbol": symbol, "price_exp": 6, "qty_exp": 2, "tick": "0.000001",
            "lot": "0.01", "min_notional": "5", "maker_fee": "0.0002", "taker_fee": "0.0005", "slippage": "0.0005",
        })  # fmt: skip
    (root / "refdata.json").write_text(json.dumps({"instruments": refdata}))
    return root / "col"

import random
from decimal import ROUND_HALF_UP, Decimal, localcontext

import numpy as np
import polars as pl
import pytest

from research.chain import bars, univ3
from research.data.binance import DataError


def test_price_matches_arbitrary_precision():
    rng = random.Random(7)
    with localcontext() as ctx:
        ctx.prec = 120
        for _ in range(5_000):
            # 1 WETH 从 1 美元到 100 万美元
            p = int(Decimal(10 ** rng.uniform(0, 6) / 1e12).sqrt() * 2**96) + rng.randrange(1 << 40)
            exact = (Decimal(p) / 2**96) ** 2 * 10**12 * 10**bars.PRICE_EXP
            assert bars.price_fixed(p) == int(exact.quantize(Decimal(1), rounding=ROUND_HALF_UP))


def swap(block, time_s, price, liquidity=1000, amount0=-(10**18), tick=0):
    return dict.fromkeys(univ3.SCHEMA) | {
        "block": block, "log_index": 0, "time_s": time_s, "kind": "swap", "amount0": str(amount0),
        "amount1": "0", "liquidity": str(liquidity), "sqrt_price_x96": str(sqrt_x96(price)),
        "tick": tick,
    }  # fmt: skip


def change(block, time_s, kind, liquidity, lower, upper):
    return dict.fromkeys(univ3.SCHEMA) | {
        "block": block, "log_index": 0, "time_s": time_s, "kind": kind, "amount0": "0",
        "amount1": "0", "liquidity": str(liquidity), "tick_lower": lower, "tick_upper": upper,
    }  # fmt: skip


def sqrt_x96(price):
    with localcontext() as ctx:
        ctx.prec = 60
        return int((Decimal(price) / 10**12).sqrt() * 2**96)


def write(root, chunks, fees):
    """chunks：起始块 → 事件；fees：块 → gas 价。gas 那一步用真实代码走一遍。"""
    lake, gas = root / "lake", root / "gas"
    lake.mkdir()
    times = {}
    for first, rows in chunks.items():
        pl.DataFrame(rows, schema=univ3.SCHEMA).write_parquet(lake / f"{first}.parquet")
        times |= {r["block"]: r["time_s"] for r in rows}

    def headers(blocks):
        return [
            {"number": hex(b), "timestamp": hex(times[b]), "baseFeePerGas": hex(fees.get(b, 10))}
            for b in blocks
        ]

    return lake, gas, headers


C = univ3.CHUNK


def test_bars_by_hand(tmp_path):
    t = 60 * 1000  # 第 1000 分钟
    lake, gas, headers = write(
        tmp_path,
        {
            0: [
                change(1, t, "mint", 5, -10, 10),  # 还没有状态，不影响
                swap(2, t + 30, 3000),  # 第一笔：1000 分钟不完整，不出 K 线
                swap(3, t + 60, 3010, amount0=10**18 + 3 * 10**13),  # 正好在整分钟上，属于 1001
                swap(4, t + 90, 2990, amount0=2 * 10**18 + 3 * 10**13),  # 零头加起来才够进一位
                swap(5, t + 119, 3005, liquidity=2000),
                # 1002 没有任何事件
                change(6, t + 180, "mint", 500, -10, 10),  # 1003：在区间内
                change(7, t + 181, "mint", 900, 10, 20),  # 上沿外：价格在 0，不算
                change(8, t + 182, "burn", 100, 0, 10),  # 下沿是包含的
                swap(C - 1, t + 240, 3020, liquidity=2400),  # 1004 跨两段
            ],
            C: [swap(C, t + 241, 3030, liquidity=2400), swap(C + 1, t + 300, 1)],  # 1005 不完整
        },
        {5: 11, 8: 12, C - 1: 13, C: 14},
    )
    assert bars.fetch_gas(lake, gas, headers) == 2
    assert bars.fetch_gas(lake, gas, headers) == 0  # 已有的不重取
    got = bars.build_bars(lake, gas)
    minute = 60_000_000_000
    want = [
        # 开     高     低     收    成交量 流动性 gas
        (1001, 3000, 3010, 2990, 3005, 4.0001, 2000.0, 11),
        (1002, 3005, 3005, 3005, 3005, 0.0, 2000.0, 11),
        (1003, 3005, 3005, 3005, 3005, 0.0, 2400.0, 12),
        (1004, 3005, 3030, 3005, 3030, 2.0, 2400.0, 14),
    ]
    rows = list(zip(*(a.tolist() for a in got.values()), strict=True))
    assert rows == [(m * minute, *(x * 10**4 for x in p), v, q, g) for m, *p, v, q, g in want]


def test_volume_is_rounded_like_the_live_gateway():
    """实盘的网关把一分钟的成交量四舍五入成 4 位小数的整数，策略看到的是它除以 10^4。两边要逐位相同。"""
    unit = 10**14  # 最小的一格是 0.0001 WETH
    assert [bars.volume(w) for w in (0, unit // 2 - 1, unit // 2, unit)] == [
        0.0,
        0.0,
        0.0001,
        0.0001,
    ]
    for raw in np.random.default_rng(0).integers(0, 10**10, 1000).tolist():
        assert bars.volume(raw * unit + unit // 2 - 1) == raw / 10**4


def test_refuses_incomplete_or_inconsistent_input(tmp_path):
    t = 60_000
    chunks = {k: [swap(k + 1, t + k // 1000, 3000)] for k in (0, C, 2 * C)}
    lake, gas, headers = write(tmp_path, chunks, {})
    with pytest.raises(DataError, match="gas"):
        bars.build_bars(lake, gas)

    def wrong_time(blocks):
        return [h | {"timestamp": "0x1"} for h in headers(blocks)]

    with pytest.raises(DataError, match="时间对不上"):
        bars.fetch_gas(lake, gas, wrong_time)
    bars.fetch_gas(lake, gas, headers)
    (lake / f"{C}.parquet").unlink()
    with pytest.raises(DataError, match="缺块"):
        bars.build_bars(lake, gas)

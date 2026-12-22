"""Uniswap v3 单个价格区间内的兑换公式。全部是大整数运算，取整方向和合约一致。

对应合约里的 SqrtPriceMath、SwapMath（v3-core）。价格用合约的写法：sqrtP = √(token1/token0) × 2^96。
"""

Q96 = 1 << 96
FEE_ONE = 1_000_000  # 费率的单位是百万分之一
MAX_TICK = 887_272
# 第 i 个是 √(1.0001^-(2^i)) × 2^128，照抄自 v3-core 的 TickMath.sol
_TICK_RATIOS = [
    0xFFFCB933BD6FAD37AA2D162D1A594001,
    0xFFF97272373D413259A46990580E213A,
    0xFFF2E50F5F656932EF12357CF3C7FDCC,
    0xFFE5CACA7E10E4E61C3624EAA0941CD0,
    0xFFCB9843D60F6159C9DB58835C926644,
    0xFF973B41FA98C081472E6896DFB254C0,
    0xFF2EA16466C96A3843EC78B326B52861,
    0xFE5DEE046A99A2A811C461F1969C3053,
    0xFCBE86C7900A88AEDCFFC83B479AA3A4,
    0xF987A7253AC413176F2B074CF7815E54,
    0xF3392B0822B70005940C7A398E4B70F3,
    0xE7159475A2C29B7443B29C7FA6E889D9,
    0xD097F3BDFD2022B8845AD8F792AA5825,
    0xA9F746462D870FDF8A65DC1F90E061E5,
    0x70D869A156D2A1B890BB3DF62BAF32F7,
    0x31BE135F97D08FD981231505542FCFA6,
    0x9AA508B5B7A84E1C677DE54F3E99BC9,
    0x5D6AF8DEDB81196699C329225EE604,
    0x2216E584F5FA1EA926041BEDFE98,
    0x48A170391F7DC42444E8FA2,
]


def _ceil_div(a: int, b: int) -> int:
    return -(-a // b)


def price_at_tick(tick: int) -> int:
    """tick 对应的 sqrtPriceX96，和合约的 getSqrtRatioAtTick 逐位一致。"""
    if abs(tick) > MAX_TICK:
        raise ValueError(f"tick 超出范围：{tick}")
    ratio = 1 << 128
    for i, factor in enumerate(_TICK_RATIOS):
        if abs(tick) >> i & 1:
            ratio = ratio * factor >> 128
    if tick > 0:
        ratio = ((1 << 256) - 1) // ratio
    return _ceil_div(ratio, 1 << 32)


def next_price_from_amount0(p: int, liquidity: int, amount: int, add: bool) -> int:
    """池子收进（add）或付出 amount 个 token0 之后的价格，向上取整。"""
    n = liquidity << 96
    d = n + amount * p if add else n - amount * p
    if d <= 0:
        raise ValueError("区间内的流动性不够付出这么多 token0")
    return _ceil_div(n * p, d)


def next_price_from_amount1(p: int, liquidity: int, amount: int, add: bool) -> int:
    """池子收进（add）或付出 amount 个 token1 之后的价格，向下取整。"""
    if add:
        return p + (amount << 96) // liquidity
    q = p - _ceil_div(amount << 96, liquidity)
    if q <= 0:
        raise ValueError("区间内的流动性不够付出这么多 token1")
    return q


def amount0_delta(p: int, q: int, liquidity: int, round_up: bool) -> int:
    """价格在 p 和 q 之间移动时，token0 变化的数量。"""
    lo, hi = min(p, q), max(p, q)
    n = (liquidity << 96) * (hi - lo)
    return _ceil_div(_ceil_div(n, hi), lo) if round_up else n // hi // lo


def amount1_delta(p: int, q: int, liquidity: int, round_up: bool) -> int:
    n = liquidity * abs(q - p)
    return _ceil_div(n, Q96) if round_up else n >> 96


def swap_exact_in(
    p: int, liquidity: int, amount_in: int, zero_for_one: bool, fee: int
) -> tuple[int, int]:
    """投入 amount_in（含手续费），返回 (新价格, 得到的数量)。假设不跨 tick。

    zero_for_one：投入 token0 换 token1，价格下跌。
    """
    net = amount_in * (FEE_ONE - fee) // FEE_ONE
    if zero_for_one:
        q = next_price_from_amount0(p, liquidity, net, add=True)
        return q, amount1_delta(p, q, liquidity, round_up=False)
    q = next_price_from_amount1(p, liquidity, net, add=True)
    return q, amount0_delta(p, q, liquidity, round_up=False)


def swap_exact_out(
    p: int, liquidity: int, amount_out: int, zero_for_one: bool, fee: int
) -> tuple[int, int]:
    """要得到 amount_out，返回 (新价格, 要投入的数量，含手续费)。假设不跨 tick。"""
    if zero_for_one:
        q = next_price_from_amount1(p, liquidity, amount_out, add=False)
    else:
        q = next_price_from_amount0(p, liquidity, amount_out, add=False)
    return q, amount_in_for_move(p, q, liquidity, fee)


def amount_in_for_move(p: int, q: int, liquidity: int, fee: int) -> int:
    """把价格从 p 推到 q 要投入多少，含手续费。"""
    delta = amount0_delta if q < p else amount1_delta
    net = delta(p, q, liquidity, round_up=True)
    return net + _ceil_div(net * fee, FEE_ONE - fee)


def amount_out_for_move(p: int, q: int, liquidity: int) -> int:
    delta = amount1_delta if q < p else amount0_delta
    return delta(p, q, liquidity, round_up=False)

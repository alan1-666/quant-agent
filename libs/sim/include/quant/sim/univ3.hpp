#pragma once

// Uniswap v3 在一个价格区间内的兑换公式。取整方向和合约（v3-core 的 SqrtPriceMath、SwapMath）一致，
// 不跨 tick 的真实交易重放出来逐位相等。Python 版在 research/chain/v3math.py，两边互相对照。
//
// 价格用合约的写法：√(token1 ÷ token0) × 2^96。数量都是链上的最小单位（WETH 是 10^-18，USDC 是
// 10^-6）。

#include <cstdint>

#define BOOST_MP_STANDALONE
#include <boost/multiprecision/cpp_int.hpp>

namespace quant::sim::univ3 {

// 512 位无符号整数，溢出和减成负数都抛异常。合约中间结果最多用到约 420 位。
using Int = boost::multiprecision::checked_uint512_t;

struct Swap {
    Int price_after;
    Int in;  // 投入，含手续费
    Int out; // 得到
};

// down：投入 token0 换 token1，价格下跌。fee_ppm：手续费率，百万分之一。
Swap exact_in(const Int& price, const Int& liquidity, const Int& amount, bool down,
              std::uint32_t fee_ppm);
// 区间里的流动性不够付出这么多时抛 std::domain_error。
Swap exact_out(const Int& price, const Int& liquidity, const Int& amount, bool down,
               std::uint32_t fee_ppm);
// 把价格推到 target 为止。
Swap to_price(const Int& price, const Int& liquidity, const Int& target, std::uint32_t fee_ppm);

} // namespace quant::sim::univ3

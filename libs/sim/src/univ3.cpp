#include "quant/sim/univ3.hpp"

#include <stdexcept>

namespace quant::sim::univ3 {

namespace {

constexpr std::uint32_t kFeeOne = 1'000'000;

Int ceil_div(const Int& a, const Int& b) {
    return a / b + (a % b != 0 ? 1 : 0);
}

// 价格在 p 和 q 之间移动时，token0 / token1 变化的数量。
Int delta0(const Int& p, const Int& q, const Int& l, bool round_up) {
    const Int &lo = p < q ? p : q, &hi = p < q ? q : p;
    Int n = (l << 96) * (hi - lo);
    return round_up ? ceil_div(ceil_div(n, hi), lo) : Int(n / hi / lo);
}
Int delta1(const Int& p, const Int& q, const Int& l, bool round_up) {
    Int n = l * (p < q ? q - p : p - q);
    return round_up ? ceil_div(n, Int(1) << 96) : Int(n >> 96);
}

Int in_for_move(const Int& p, const Int& q, const Int& l, bool down, std::uint32_t fee) {
    Int net = down ? delta0(p, q, l, true) : delta1(p, q, l, true);
    return net + ceil_div(net * fee, kFeeOne - fee);
}
Int out_for_move(const Int& p, const Int& q, const Int& l, bool down) {
    return down ? delta1(p, q, l, false) : delta0(p, q, l, false);
}

} // namespace

Swap exact_in(const Int& p, const Int& l, const Int& amount, bool down, std::uint32_t fee) {
    Int net = amount * (kFeeOne - fee) / kFeeOne;
    Int n = l << 96;
    Int q = down ? ceil_div(n * p, n + net * p) : Int(p + (net << 96) / l);
    return {q, amount, out_for_move(p, q, l, down)};
}

Swap exact_out(const Int& p, const Int& l, const Int& amount, bool down, std::uint32_t fee) {
    Int q;
    if (down) {
        Int step = ceil_div(amount << 96, l);
        if (step >= p)
            throw std::domain_error("区间内的流动性不够付出这么多 token1");
        q = p - step;
    } else {
        Int n = l << 96, used = amount * p;
        if (used >= n)
            throw std::domain_error("区间内的流动性不够付出这么多 token0");
        q = ceil_div(n * p, n - used);
    }
    return {q, in_for_move(p, q, l, down, fee), amount};
}

Swap to_price(const Int& p, const Int& l, const Int& target, std::uint32_t fee) {
    bool down = target < p;
    return {target, in_for_move(p, target, l, down, fee), out_for_move(p, target, l, down)};
}

} // namespace quant::sim::univ3

#pragma once

// 定点数：价格和数量在整条链路上都是 64 位整数，真实值 = raw × 10^-exp。
// exp 是小数位数，每个品种自己定（比如 BTCUSDT 价格 exp = 1，数量 exp = 3）。
//
// 为什么不用 double：0.1 在二进制里存不准，累加和比较会差一点点；
// 交易所的价格和数量本来就是十进制的定长小数，用整数表示没有任何误差。
// double 只出现在交给策略算信号的 K 线里，转换都经过这个文件。

#include <cmath>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace quant::core {

// 用不同的类型包一层，编译器就不会让价格和数量互相赋值或比较。
struct Price {
    std::int64_t raw{};
    friend auto operator<=>(const Price&, const Price&) = default;
};
struct Qty {
    std::int64_t raw{};
    friend auto operator<=>(const Qty&, const Qty&) = default;
};

inline constexpr int kMaxExp = 18; // 10^18 是 int64 放得下的最大 10 的幂

// 10 的 exp 次方。exp 必须在 [0, kMaxExp]。
constexpr std::int64_t pow10(int exp) {
    std::int64_t v = 1;
    for (int i = 0; i < exp; ++i)
        v *= 10;
    return v;
}

// 把十进制字符串精确地转成 raw，比如 ("123.45", 2) → 12345。
// 不接受：空串、多余字符、指数写法（如 "1e-05"）、溢出、小数位超过 exp 且多出来的不是 0。
// 多出来的 0 可以有：交易所常把 "0.001" 写成 "0.00100000"。
std::optional<std::int64_t> parse_fixed(std::string_view text, int exp);

// raw 转回十进制字符串，小数位固定为 exp 位：(12345, 2) → "123.45"，(-5, 3) → "-0.005"。
std::string format_fixed(std::int64_t raw, int exp);

// raw 转 double，给策略算信号用。
// |raw| < 2^53 时，结果就是离真实十进制值最近的那个 double，和把 "67123.1" 这样的文本直接
// 解析成 double 一位不差。|raw| < 10^15（15 位有效数字）时，再用 from_double 转回来保证得到原值；
// 更大的数往返可能差 1。真实的价格和数量远小于这个范围。
inline double to_double(std::int64_t raw, int exp) {
    return static_cast<double>(raw) / static_cast<double>(pow10(exp));
}

// double 转 raw，取最近的整数（恰好一半时远离 0）。NaN、无穷大或超出 int64 范围时返回空。
//
// 只提供「取最近」，不提供向上、向下：value × 10^exp 这一步在浮点里就会有误差，
// 比如 1.1 × 100 算出来是 110.00000000000001，向上取整会得到 111，凭空多出一个最小单位。
// 要按步长向上或向下取整，先用这个函数转成 raw，再用下面的整数函数，那是精确的。
std::optional<std::int64_t> from_double(double value, int exp);

// 按步长取整（步长是最小价格变动或最小下单量，必须为正）。
// floor / ceil 是数学意义上的向下、向上，对负数也成立；trunc 向 0 靠拢，用来缩小仓位。
constexpr std::int64_t floor_to_step(std::int64_t raw, std::int64_t step) {
    std::int64_t r = raw % step;
    return r < 0 ? raw - r - step : raw - r;
}
constexpr std::int64_t ceil_to_step(std::int64_t raw, std::int64_t step) {
    std::int64_t r = raw % step;
    return r > 0 ? raw - r + step : raw - r;
}
constexpr std::int64_t trunc_to_step(std::int64_t raw, std::int64_t step) {
    return raw - raw % step;
}

// ---- 金额 ----
// 钱（现金、名义价值、手续费、资金费）统一用 int64，单位是 10^-8 个计价货币（USDT）。
// 最大能表示约 922 亿，远超我们的规模。费率也用同样的 10^-8：0.0005 就是 50'000。
using Money = std::int64_t;
inline constexpr int kMoneyExp = 8;
inline constexpr std::int64_t kMoneyOne = 100'000'000;

// a × b ÷ den，中间用 128 位，结果四舍五入（刚好一半时远离 0）。den 必须大于 0。
// 结果放不进 int64 时抛 std::overflow_error：金额算错比程序停下更糟。
std::int64_t mul_div_round(std::int64_t a, std::int64_t b, std::int64_t den);

// 价格 × 数量 = 名义价值（Money）。要求 price_exp + qty_exp <= 8，这样结果是精确的，没有舍入。
Money notional(std::int64_t price_raw, int price_exp, std::int64_t qty_raw, int qty_exp);

} // namespace quant::core

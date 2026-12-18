#include "quant/core/fixed.hpp"

#include <limits>

namespace quant::core {

std::optional<std::int64_t> parse_fixed(std::string_view text, int exp) {
    if (exp < 0 || exp > kMaxExp || text.empty())
        return std::nullopt;
    bool negative = text.front() == '-';
    if (negative || text.front() == '+')
        text.remove_prefix(1);

    // 按负数累加：int64 的负数范围比正数多 1，这样最小值也能表示。
    std::int64_t value = 0;
    int digits = 0, fraction_digits = 0;
    bool seen_dot = false;
    for (char c : text) {
        if (c == '.') {
            if (seen_dot)
                return std::nullopt;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9')
            return std::nullopt;
        ++digits;
        if (seen_dot && fraction_digits == exp) {
            if (c != '0')
                return std::nullopt; // 精度不够，不能悄悄丢掉
            continue;
        }
        if (seen_dot)
            ++fraction_digits;
        if (__builtin_mul_overflow(value, 10, &value) ||
            __builtin_sub_overflow(value, c - '0', &value))
            return std::nullopt;
    }
    if (digits == 0)
        return std::nullopt;
    for (; fraction_digits < exp; ++fraction_digits)
        if (__builtin_mul_overflow(value, 10, &value))
            return std::nullopt;
    if (negative)
        return value;
    if (value == std::numeric_limits<std::int64_t>::min())
        return std::nullopt;
    return -value;
}

std::string format_fixed(std::int64_t raw, int exp) {
    // 取绝对值时用无符号数，int64 的最小值取负会溢出。
    std::uint64_t magnitude =
        raw < 0 ? 0 - static_cast<std::uint64_t>(raw) : static_cast<std::uint64_t>(raw);
    std::string digits = std::to_string(magnitude);
    if (static_cast<int>(digits.size()) <= exp)
        digits.insert(0, static_cast<std::size_t>(exp) + 1 - digits.size(), '0');
    if (exp > 0)
        digits.insert(digits.size() - static_cast<std::size_t>(exp), 1, '.');
    return raw < 0 ? "-" + digits : digits;
}

std::optional<std::int64_t> from_double(double value, int exp) {
    if (exp < 0 || exp > kMaxExp)
        return std::nullopt;
    double scaled = std::round(value * static_cast<double>(pow10(exp)));
    // 2^63 能被 double 精确表示；int64 的最大值不能，所以上界用小于号。
    if (!(scaled >= -0x1p63 && scaled < 0x1p63))
        return std::nullopt; // NaN 也走这里
    return static_cast<std::int64_t>(scaled);
}

} // namespace quant::core

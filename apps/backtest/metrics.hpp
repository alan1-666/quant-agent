#pragma once

// 绩效指标。口径和常见的开源实现（quantstats、empyrical）一致，写在每个字段旁边。
// 只用加减乘除和开方：这些在 IEEE 754 下结果唯一，所以 Mac 和 Linux 算出来逐位相同。
// 不用 pow / exp / log，它们在不同的数学库里最后一位可能不同。需要复利年化时在 Python 里算。

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace quant::backtest {

inline constexpr std::int64_t kDayNs = 86'400'000'000'000;
inline constexpr double kDaysPerYear = 365.0; // 加密市场全年无休

struct Period {
    std::string label; // "2026" 或 "2026-10"
    double ret{};      // 这段时间的收益率：期末 ÷ 期初 − 1
};

struct Metrics {
    double total_return{}; // 期末权益 ÷ 初始资金 − 1
    // 日收益率的平均值 × 365。这是算术年化，不是复合收益：波动大时它会明显高于真实的复合收益，
    // 甚至总收益为负时它还是正的。判断策略赚不赚钱看 total_return 和 sharpe，不要看它。
    double annual_return_arithmetic{};
    double volatility{};   // 日收益率的样本标准差（除以 n − 1）× √365
    double sharpe{};       // 日均收益 ÷ 日收益样本标准差 × √365，无风险利率取 0
    double sortino{};      // 日均收益 ÷ 下行偏差 × √365；下行偏差 = √(Σ min(r, 0)² ÷ n)
    double max_drawdown{}; // 权益相对历史最高点的最大跌幅，负数。按每分钟的权益算
    int days{};            // 日收益率的个数
    std::vector<Period> years, months;
};

// times_ns[i] 是 equity[i] 的时刻，按分钟递增；initial 是 times_ns[0] 之前的初始资金。
// 日收益率取每个 UTC 零点的权益；最后不满一天的部分算作最后一个「日」。
Metrics compute_metrics(double initial, std::span<const std::int64_t> times_ns,
                        std::span<const double> equity);

} // namespace quant::backtest

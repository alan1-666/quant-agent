#include "metrics.hpp"

#include <cmath>

#include <gtest/gtest.h>

using namespace quant::backtest;

namespace {

// 47 个点：2025-12-15 到 2026-01-28 每天零点一个，中间插一个盘中的深坑，最后加一个不满一天的点。
// 期望值由 numpy 独立算出（脚本见 docs/notes/backtest.md），不是用这里的代码反推的。
const std::int64_t kTimes[] = {
    1765843200000000000, 1765929600000000000, 1766016000000000000, 1766102400000000000,
    1766188800000000000, 1766275200000000000, 1766361600000000000, 1766448000000000000,
    1766534400000000000, 1766620800000000000, 1766707200000000000, 1766793600000000000,
    1766880000000000000, 1766966400000000000, 1767052800000000000, 1767139200000000000,
    1767225600000000000, 1767312000000000000, 1767398400000000000, 1767484800000000000,
    1767528000000000000, 1767571200000000000, 1767657600000000000, 1767744000000000000,
    1767830400000000000, 1767916800000000000, 1768003200000000000, 1768089600000000000,
    1768176000000000000, 1768262400000000000, 1768348800000000000, 1768435200000000000,
    1768521600000000000, 1768608000000000000, 1768694400000000000, 1768780800000000000,
    1768867200000000000, 1768953600000000000, 1769040000000000000, 1769126400000000000,
    1769212800000000000, 1769299200000000000, 1769385600000000000, 1769472000000000000,
    1769558400000000000, 1769644800000000000, 1769666400000000000};
const double kEquity[] = {10070.94, 9871.54,  10029.58, 10228.27, 9839.39,  9592.97,  9627.1,
                          9575.83,  9582.19,  9428.29,  9603.54,  9762.54,  9785.19,  10015.59,
                          10119.25, 9955.46,  10038.84, 9856.35,  10039.38, 10039.39, 8031.51,
                          10012.31, 9885.97,  10137.58, 10116.38, 10039.84, 9979.17,  10095.39,
                          10179.27, 10273.48, 10372.27, 10826.92, 10749.74, 10650.36, 10487.67,
                          10627.36, 10877.95, 10864.04, 10692.35, 10526.73, 10674.23, 10843.58,
                          10972.22, 10837.15, 10898.3,  10934.64, 11043.99};

void expect_close(double got, double want) {
    EXPECT_NEAR(got, want, std::abs(want) * 1e-12) << got << " vs " << want;
}

} // namespace

TEST(Metrics, MatchAnIndependentNumpyImplementation) {
    auto m = compute_metrics(10'000.0, kTimes, kEquity);
    EXPECT_EQ(m.days, 46); // 45 个整天，加最后不满一天的那一段
    expect_close(m.total_return, 0.10439899999999991);
    expect_close(m.annual_return_arithmetic, 0.8332136214221899);
    expect_close(m.volatility, 0.3015612888137725);
    expect_close(m.sharpe, 2.7629992718884298);
    expect_close(m.sortino, 4.351488480339669);
    expect_close(m.max_drawdown,
                 -0.21477336832132898); // 来自盘中的那个深坑：日线上看不到，但回撤要算
}

TEST(Metrics, SplitsReturnsByCalendarYearAndMonthInUtc) {
    auto m = compute_metrics(10'000.0, kTimes, kEquity);
    ASSERT_EQ(m.months.size(), 2u);
    EXPECT_EQ(m.months[0].label,
              "2025-12"); // 零点的那个点算前一天的收盘，所以 1 月 1 日零点归 12 月
    EXPECT_EQ(m.months[1].label, "2026-01");
    expect_close(m.months[0].ret, 0.0038839999999999986);
    expect_close(m.months[1].ret, 0.10012611018802975);
    ASSERT_EQ(m.years.size(), 2u);
    EXPECT_EQ(m.years[0].label, "2025");
    EXPECT_EQ(m.years[1].label, "2026");
    expect_close(m.years[0].ret, m.months[0].ret);
    // 各段的收益连乘起来等于总收益
    expect_close((1 + m.months[0].ret) * (1 + m.months[1].ret) - 1, m.total_return);
}

TEST(Metrics, DegenerateInputsDoNotDivideByZero) {
    EXPECT_EQ(compute_metrics(10'000.0, {}, {}).days, 0);

    const std::int64_t t[] = {kDayNs, 2 * kDayNs, 3 * kDayNs};
    const double flat[] = {100.0, 100.0, 100.0};
    auto m =
        compute_metrics(100.0, t, flat); // 权益不动：波动为 0，夏普和索提诺记 0 而不是无穷或 NaN
    EXPECT_EQ(m.sharpe, 0.0);
    EXPECT_EQ(m.sortino, 0.0);
    EXPECT_EQ(m.max_drawdown, 0.0);

    const double up[] = {101.0, 102.0, 103.0};
    m = compute_metrics(100.0, t, up); // 只涨不跌：没有下行偏差
    EXPECT_GT(m.sharpe, 0.0);
    EXPECT_EQ(m.sortino, 0.0);

    const double one[] = {110.0};
    m = compute_metrics(100.0, std::span(t, 1), one); // 只有一天：没法算标准差
    EXPECT_EQ(m.days, 1);
    EXPECT_EQ(m.sharpe, 0.0);
    expect_close(m.total_return, 0.1);
}

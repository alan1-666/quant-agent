#include "metrics.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>

namespace quant::backtest {

namespace {
// 这个时刻所在的那一天（UTC）是哪年哪月。日线的时刻是零点，代表前一天的收盘，所以调用方先减 1
// 纳秒。
std::pair<int, unsigned> year_month(std::int64_t t_ns) {
    using namespace std::chrono;
    std::int64_t day = t_ns >= 0 ? t_ns / kDayNs : -((-t_ns + kDayNs - 1) / kDayNs);
    year_month_day ymd{sys_days{days{day}}};
    return {static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month())};
}

// 把按日的权益切成自然年或自然月，每段的收益率 = 段末 ÷ 上一段末 − 1。
std::vector<Period> split(double initial, const std::vector<std::int64_t>& t,
                          const std::vector<double>& e, bool by_month) {
    std::vector<Period> out;
    double start = initial;
    for (std::size_t i = 0; i < t.size(); ++i) {
        auto [y, m] = year_month(t[i] - 1);
        char label[16];
        if (by_month)
            std::snprintf(label, sizeof label, "%04d-%02u", y, m);
        else
            std::snprintf(label, sizeof label, "%04d", y);
        if (out.empty() || out.back().label != label) {
            if (!out.empty())
                start = e[i - 1];
            out.push_back({label, 0.0});
        }
        out.back().ret = e[i] / start - 1.0;
    }
    return out;
}
} // namespace

Metrics compute_metrics(double initial, std::span<const std::int64_t> times_ns,
                        std::span<const double> equity) {
    Metrics m;
    if (equity.empty() || initial <= 0)
        return m;

    // 最大回撤：逐分钟
    double peak = initial;
    for (double e : equity) {
        if (e > peak)
            peak = e;
        double dd = e / peak - 1.0;
        if (dd < m.max_drawdown)
            m.max_drawdown = dd;
    }
    m.total_return = equity.back() / initial - 1.0;

    // 按日取样
    std::vector<std::int64_t> day_t;
    std::vector<double> day_e;
    for (std::size_t i = 0; i < equity.size(); ++i)
        if (times_ns[i] % kDayNs == 0 || i + 1 == equity.size()) {
            day_t.push_back(times_ns[i]);
            day_e.push_back(equity[i]);
        }
    std::vector<double> r;
    double prev = initial;
    for (double e : day_e) {
        r.push_back(e / prev - 1.0);
        prev = e;
    }
    m.days = static_cast<int>(r.size());

    double n = static_cast<double>(r.size());
    double sum = 0;
    for (double x : r)
        sum += x;
    double mean = sum / n;
    double sq = 0, down = 0;
    for (double x : r) {
        sq += (x - mean) * (x - mean);
        if (x < 0)
            down += x * x;
    }
    double root_year = std::sqrt(kDaysPerYear);
    m.annual_return_arithmetic = mean * kDaysPerYear;
    if (r.size() >= 2) {
        double sd = std::sqrt(sq / (n - 1.0));
        m.volatility = sd * root_year;
        if (sd > 0)
            m.sharpe = mean / sd * root_year;
    }
    double downside = std::sqrt(down / n);
    if (downside > 0)
        m.sortino = mean / downside * root_year;

    m.years = split(initial, day_t, day_e, false);
    m.months = split(initial, day_t, day_e, true);
    return m;
}

} // namespace quant::backtest

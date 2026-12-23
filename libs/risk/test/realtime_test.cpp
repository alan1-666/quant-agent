#include "quant/risk/realtime.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

#include <gtest/gtest.h>

using namespace quant::core;
using namespace quant::risk;

namespace {
constexpr Money kUsd = kMoneyOne;
constexpr std::int64_t kSec = 1'000'000'000, kDay = 86'400 * kSec;

// 一切正常：当日开始和峰值都是 1 万，现在也是 1 万。
Facts calm() {
    Facts f;
    f.equity = 10'000 * kUsd;
    f.marks = {.day = 1, .day_start = 10'000 * kUsd, .peak = 10'000 * kUsd};
    return f;
}
std::vector<Trigger> run(const Facts& f, const RealtimeLimits& l = {}) {
    std::vector<Trigger> out;
    evaluate(l, f, out);
    return out;
}
std::optional<Trigger> find(const std::vector<Trigger>& all, Reason why) {
    for (const auto& t : all)
        if (t.reason == why)
            return t;
    return {};
}
} // namespace

TEST(Realtime, NothingTriggersWhenAllIsCalm) {
    EXPECT_TRUE(run(calm()).empty());
}

TEST(Realtime, DayLossTriggersExactlyAtThreePercent) {
    Facts f = calm();
    f.equity = 9'700 * kUsd + 1; // 差 10^-8 美元不到 3%
    EXPECT_TRUE(run(f).empty());
    f.equity = 9'700 * kUsd;
    auto t = run(f);
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].reason, Reason::DayLoss);
    EXPECT_EQ(t[0].scope, Scope::Strategy);
    EXPECT_EQ(t[0].state, CircuitState::ReduceOnly);
    EXPECT_EQ(t[0].value, 3'000'000);
    EXPECT_EQ(t[0].limit, 3'000'000);
}

TEST(Realtime, DrawdownIsMeasuredFromThePeakNotFromTheDay) {
    Facts f = calm();
    f.marks.peak = 12'000 * kUsd;
    f.marks.day_start = f.equity = 10'800 * kUsd + 1; // 今天没亏，离峰值差一点到 10%
    EXPECT_TRUE(run(f).empty());
    f.marks.day_start = f.equity = 10'800 * kUsd;
    auto t = run(f);
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].reason, Reason::Drawdown);
    EXPECT_EQ(t[0].state, CircuitState::Halted);
    EXPECT_EQ(t[0].value, 10'000'000);
}

TEST(Realtime, MarginRatio) {
    Facts f = calm();
    f.maint_margin = 5'000 * kUsd - 1;
    EXPECT_TRUE(run(f).empty());
    f.maint_margin = 5'000 * kUsd;
    auto t = find(run(f), Reason::MarginRatio);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->scope, Scope::Account);
    EXPECT_EQ(t->value, 50'000'000);
}

TEST(Realtime, LiquidationDistance) {
    Facts f = calm();
    f.liq_distance = 5'000'001;
    f.liq_instrument = 2;
    EXPECT_TRUE(run(f).empty());
    f.liq_distance = 5'000'000;
    auto t = find(run(f), Reason::LiqDistance);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->state, CircuitState::Flatten);
    EXPECT_EQ(t->instrument_id, 2u);
}

TEST(Realtime, UnknownOrderAge) {
    Facts f = calm();
    f.unknown_age_ns = 30 * kSec - 1;
    EXPECT_TRUE(run(f).empty());
    f.unknown_age_ns = 30 * kSec;
    auto t = find(run(f), Reason::UnknownOrder);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->scope, Scope::Venue); // 回报不可信的是整家场所
    EXPECT_EQ(t->state, CircuitState::ReduceOnly);
}

TEST(Realtime, TrapReconcileAndRejects) {
    Facts f = calm();
    f.trapped = true;
    f.reconcile_diff = -5;
    f.diff_instrument = 3;
    f.venue_rejects = 9;
    auto t = run(f);
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(find(t, Reason::StrategyTrap)->state, CircuitState::ReduceOnly);
    auto diff = find(t, Reason::ReconcileDiff);
    EXPECT_EQ(diff->state, CircuitState::Halted);
    EXPECT_EQ(diff->scope, Scope::Account);
    EXPECT_EQ(diff->value, -5);
    EXPECT_EQ(diff->instrument_id, 3u);
    f.venue_rejects = 10;
    EXPECT_EQ(find(run(f), Reason::VenueRejects)->state, CircuitState::ReduceOnly);
}

TEST(Realtime, WalletFundsCap) {
    RealtimeLimits l;
    l.max_funds = 10'000 * kUsd;
    Facts f = calm();
    EXPECT_TRUE(run(f, l).empty()); // 刚好等于上限
    f.equity += 1;
    auto t = find(run(f, l), Reason::WalletFunds);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->state, CircuitState::ReduceOnly);
}

TEST(Realtime, EveryRuleCanBeOverriddenPerStrategy) {
    RealtimeLimits l;
    l.day_loss = {1'000'000, CircuitState::Flatten};
    Facts f = calm();
    f.equity = 9'900 * kUsd;
    auto t = run(f, l);
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].state, CircuitState::Flatten);
    EXPECT_TRUE(run(f).empty()); // 用默认值的另一个策略不受影响
}

TEST(Realtime, ZeroOrNegativeEquityIsTheWorstCaseNotADivisionByZero) {
    Facts f = calm();
    f.maint_margin = 1;
    for (Money e : {Money{0}, -5'000 * kUsd, std::numeric_limits<Money>::min()}) {
        f.equity = e;
        auto t = run(f);
        EXPECT_TRUE(find(t, Reason::DayLoss));
        EXPECT_TRUE(find(t, Reason::Drawdown));
        EXPECT_TRUE(find(t, Reason::MarginRatio));
    }
    // 空账户：没有亏损，也没有保证金，不算触发
    Facts empty;
    empty.marks = {.day = 1, .day_start = 0, .peak = 0};
    EXPECT_TRUE(run(empty).empty());
}

TEST(Ratio, RoundsDownAndSaturates) {
    EXPECT_EQ(ratio(1, 3), 33'333'333);
    EXPECT_EQ(ratio(-1, 3), 0);
    EXPECT_EQ(ratio(1, 0), std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(ratio(std::numeric_limits<std::int64_t>::max(), 1),
              std::numeric_limits<std::int64_t>::max());
}

TEST(EquityMarks, DaysRollAtUtcMidnightAndThePeakSurvives) {
    EquityMarks m;
    m.update(20'000 * kDay + kDay - 1, 100); // 23:59:59.999999999
    EXPECT_EQ(m.day_start, 100);
    m.update(20'000 * kDay + kDay - 1, 130);
    EXPECT_EQ(m.day_start, 100);
    EXPECT_EQ(m.peak, 130);
    m.update(20'001 * kDay, 120); // 零点整算新的一天
    EXPECT_EQ(m.day_start, 120);
    EXPECT_EQ(m.peak, 130);
    m.update(20'001 * kDay + kDay / 2, 90);
    EXPECT_EQ(m.day_start, 120);

    EquityMarks restored = m; // 重启后填回来，接着算
    restored.update(20'001 * kDay + kDay / 2 + 1, 95);
    EXPECT_EQ(restored.day_start, 120);
    EXPECT_EQ(restored.peak, 130);

    EquityMarks negative;
    negative.update(kDay, -5);
    EXPECT_EQ(negative.peak, -5); // 第一个值就是峰值，哪怕是负的
}

TEST(Realtime, BadThresholdsAreRejected) {
    RealtimeLimits l;
    EXPECT_NO_THROW(validate(l));
    l.drawdown.limit = 0;
    EXPECT_THROW(validate(l), std::invalid_argument);
    l = {};
    l.day_loss.state = CircuitState::Active; // 等于悄悄关掉这条规则
    EXPECT_THROW(validate(l), std::invalid_argument);
    l = {};
    l.max_funds = 0;
    EXPECT_THROW(validate(l), std::invalid_argument);
}

#include "quant/risk/risk.hpp"

#include <gtest/gtest.h>

using namespace quant::core;
using namespace quant::risk;

namespace {

constexpr Money kUsd = kMoneyOne;
constexpr std::int64_t kSec = 1'000'000'000;

// 价格 1 位小数、数量 3 位小数。标记价 50000.0，所以 0.001 个 = 50 美元。
struct Fixture {
    Instrument info;
    Limits limits;
    Context ctx;
    OrderRequest order{1,       1,  Side::Buy, OrderKind::PostOnly,
                       500'000, 100}; // 买 0.1 个 @ 50000 = 5000 美元

    Fixture() {
        info.id = 1;
        info.symbol = "BTCUSDT";
        info.price_exp = 1;
        info.qty_exp = 3;
        info.tick = info.lot = 1;
        limits.instruments[1] = {.max_order_notional = 20'000 * kUsd,
                                 .max_order_qty = 1'000,
                                 .max_position_notional = 30'000 * kUsd};
        limits.price_band = 2'000'000; // 2%
        limits.strategy_max_gross = 40'000 * kUsd;
        limits.account_max_gross = 50'000 * kUsd;
        limits.max_leverage_bp = 20'000; // 2 倍
        limits.strategy_orders_per_window = 10;
        limits.venue_orders_per_window = 20;
        limits.stale_after_ns = 5 * kSec;
        ctx.instrument = &info;
        ctx.now_ns = 100 * kSec;
        ctx.market_ts_ns = 99 * kSec;
        ctx.mark_price = 500'000;
        ctx.equity = 100'000 * kUsd;
    }
    Verdict run() const { return check(limits, ctx, order); }
};

} // namespace

TEST(Risk, AcceptsAnOrdinaryOrder) {
    EXPECT_EQ(Fixture{}.run(), Verdict::Ok);
}

TEST(Risk, InstrumentMustBeWhitelisted) {
    Fixture f;
    f.limits.instruments.clear();
    EXPECT_EQ(f.run(), Verdict::NotWhitelisted);
}

TEST(Risk, NeedsAMarkPrice) {
    Fixture f;
    f.ctx.mark_price = 0;
    EXPECT_EQ(f.run(), Verdict::NoMarketData);
}

TEST(Risk, SingleOrderSizeIsCappedByNotionalAndByQty) {
    Fixture f;
    f.order.qty = 400; // 0.4 × 50000 = 20000，刚好等于上限
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.order.qty = 401;
    EXPECT_EQ(f.run(), Verdict::OrderTooLarge);

    Fixture g;
    g.limits.instruments[1].max_order_qty = 99;
    EXPECT_EQ(g.run(), Verdict::OrderTooLarge);
}

TEST(Risk, LimitPriceMustStayInsideTheBandAroundTheMark) {
    Fixture f;
    f.order.price = 510'000; // +2%，刚好在边界上
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.order.price = 510'001;
    EXPECT_EQ(f.run(), Verdict::PriceOutOfBand);
    f.order.price = 490'000; // −2%
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.order.price = 489'999;
    EXPECT_EQ(f.run(), Verdict::PriceOutOfBand);
}

TEST(Risk, ProjectedPositionCountsExistingPositionAndOpenOrdersOnTheSameSide) {
    Fixture f; // 品种上限 30000 美元 = 0.6 个
    f.ctx.position = 300;
    f.ctx.open_buy_qty = 200;
    f.order.qty = 100; // 0.3 + 0.2 + 0.1 = 0.6，刚好
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.order.qty = 101;
    EXPECT_EQ(f.run(), Verdict::InstrumentLimit);

    // 反方向的在途单不算：最坏情况是它们都不成交
    Fixture g;
    g.ctx.position = 500;
    g.ctx.open_sell_qty = 500;
    g.order.qty = 101;
    EXPECT_EQ(g.run(), Verdict::InstrumentLimit);

    // 做空一样按绝对值算
    Fixture h;
    h.order.side = Side::Sell;
    h.ctx.position = -500;
    h.order.qty = 101;
    EXPECT_EQ(h.run(), Verdict::InstrumentLimit);
}

TEST(Risk, StrategyAndAccountGrossLimitsAddExposureElsewhere) {
    Fixture f;                                  // 这张单成交后本品种 5000
    f.ctx.strategy_gross_other = 35'000 * kUsd; // 合计 40000，刚好
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.ctx.strategy_gross_other += 1;
    EXPECT_EQ(f.run(), Verdict::StrategyLimit);

    Fixture g;
    g.ctx.account_gross_other = 45'000 * kUsd; // 合计 50000，刚好
    EXPECT_EQ(g.run(), Verdict::Ok);
    g.ctx.account_gross_other += 1;
    EXPECT_EQ(g.run(), Verdict::AccountLimit);
}

TEST(Risk, LeverageIsGrossExposureOverEquity) {
    Fixture f;
    f.ctx.equity = 2'500 * kUsd; // 5000 ÷ 2500 = 2 倍，刚好
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.ctx.equity -= 1;
    EXPECT_EQ(f.run(), Verdict::LeverageLimit);
    f.ctx.equity = 0;
    EXPECT_EQ(f.run(), Verdict::LeverageLimit);
    f.ctx.equity = -5 * kUsd;
    EXPECT_EQ(f.run(), Verdict::LeverageLimit);
}

TEST(Risk, OrderRateIsLimitedPerStrategyAndPerVenue) {
    Fixture f;
    f.ctx.strategy_orders_in_window = 9;
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.ctx.strategy_orders_in_window = 10;
    EXPECT_EQ(f.run(), Verdict::StrategyRate);

    Fixture g;
    g.ctx.venue_orders_in_window = 20;
    EXPECT_EQ(g.run(), Verdict::VenueRate);
}

TEST(Risk, StaleMarketDataAllowsOnlyReducingOrders) {
    Fixture f;
    f.ctx.market_ts_ns = f.ctx.now_ns - 5 * kSec; // 刚好 5 秒，不算陈旧
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.ctx.market_ts_ns -= 1;
    EXPECT_EQ(f.run(), Verdict::StaleMarketData);

    f.ctx.position = -100; // 空着 0.1，买 0.1 是减仓
    EXPECT_EQ(f.run(), Verdict::Ok);
}

TEST(Risk, ReducingMeansTheWorstCaseNeitherGrowsNorFlipsThePosition) {
    Fixture f;
    f.ctx.position = -100;
    f.order.qty = 100;
    EXPECT_TRUE(is_reducing(f.ctx, f.order)); // 买平
    f.order.qty = 101;
    EXPECT_FALSE(is_reducing(f.ctx, f.order)); // 会翻成多头
    f.order.qty = 60;
    f.ctx.open_buy_qty = 50;
    EXPECT_FALSE(is_reducing(f.ctx, f.order)); // 连同在途的买单会翻
    f.ctx.open_buy_qty = 0;
    f.ctx.position = 100;
    EXPECT_FALSE(is_reducing(f.ctx, f.order)); // 多头再买是加仓
    f.ctx.position = 0;
    EXPECT_FALSE(is_reducing(f.ctx, f.order)); // 没有仓位，谈不上减

    f.order.side = Side::Sell;
    f.ctx.position = 100;
    f.order.qty = 100;
    EXPECT_TRUE(is_reducing(f.ctx, f.order));
}

TEST(Risk, CircuitStateGatesOrders) {
    Fixture f;
    f.ctx.state = CircuitState::ReduceOnly;
    EXPECT_EQ(f.run(), Verdict::ReduceOnly);
    f.ctx.position = -100;
    EXPECT_EQ(f.run(), Verdict::Ok); // 减仓可以

    f.ctx.state = CircuitState::Flatten;
    EXPECT_EQ(f.run(), Verdict::Ok); // 平仓单本身就是减仓
    f.ctx.position = 0;
    EXPECT_EQ(f.run(), Verdict::ReduceOnly);

    f.ctx.state = CircuitState::Halted;
    f.ctx.position = -100;
    EXPECT_EQ(f.run(), Verdict::Halted); // 停机时连减仓也不发，等人处理或者升到 Flatten
}

TEST(Risk, ReducingOrdersSkipPositionAndLeverageLimitsButNotSizeBandOrRate) {
    Fixture f;
    f.ctx.position = -100;
    f.ctx.equity = 1; // 权益几乎为 0，杠杆早就超了
    f.ctx.strategy_gross_other = 1'000'000 * kUsd;
    f.ctx.account_gross_other = 1'000'000 * kUsd;
    f.limits.instruments[1].max_position_notional = 0;
    EXPECT_EQ(f.run(), Verdict::Ok); // 任何时候都要能减仓

    f.order.price = 520'000;
    EXPECT_EQ(f.run(), Verdict::PriceOutOfBand);
    f.order.price = 500'000;
    f.ctx.strategy_orders_in_window = 10;
    EXPECT_EQ(f.run(), Verdict::StrategyRate);
    f.ctx.strategy_orders_in_window = 0;
    f.limits.instruments[1].max_order_qty = 99;
    EXPECT_EQ(f.run(), Verdict::OrderTooLarge);
}

TEST(Risk, StrictestStateWins) {
    EXPECT_EQ(strictest(CircuitState::Active, CircuitState::ReduceOnly), CircuitState::ReduceOnly);
    EXPECT_EQ(strictest(CircuitState::Flatten, CircuitState::Halted), CircuitState::Flatten);
    EXPECT_EQ(strictest(CircuitState::Active, CircuitState::Active), CircuitState::Active);
}

TEST(Risk, EveryVerdictHasAName) {
    for (int v = 0; v <= static_cast<int>(Verdict::VenueRate); ++v)
        EXPECT_STRNE(to_string(static_cast<Verdict>(v)), "?");
}

TEST(Risk, AVenueOutageBlocksEvenReducingOrders) {
    Fixture f;
    f.ctx.position = 1'000;
    f.order.side = Side::Sell;
    f.ctx.state = CircuitState::Flatten;
    EXPECT_EQ(f.run(), Verdict::Ok);
    f.ctx.state = CircuitState::Unavailable;
    EXPECT_EQ(f.run(), Verdict::Halted);
}

// 行情源自己报的陈旧，不用等到时间阈值。
TEST(Risk, DeclaredStalenessOnlyAllowsReducing) {
    Fixture f;
    f.ctx.stale = true;
    EXPECT_EQ(f.run(), Verdict::StaleMarketData);
    f.ctx.position = 1'000;
    f.order.side = Side::Sell;
    EXPECT_EQ(f.run(), Verdict::Ok);
}

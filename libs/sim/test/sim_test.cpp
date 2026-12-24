#include "quant/sim/sim.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>

using namespace quant::core;
using namespace quant::sim;

namespace {

constexpr std::int64_t kMin = 60'000'000'000;
constexpr Money kUsd = kMoneyOne;

// BTCUSDT 的样子：价格 1 位小数，数量 3 位小数。
Instrument btc() {
    Instrument i;
    i.id = 1;
    i.symbol = "BTCUSDT";
    i.price_exp = 1;
    i.qty_exp = 3;
    i.tick = 1; // 0.1
    i.lot = 1;  // 0.001
    i.min_notional = 100 * kUsd;
    i.maker_fee = 20'000; // 0.02%
    i.taker_fee = 50'000; // 0.05%
    i.slippage = 20'000;  // 2 个基点
    i.half_spread_ticks = 1;
    return i;
}

std::int64_t px(const char* text) {
    return *parse_fixed(text, 1);
}
std::int64_t qty(const char* text) {
    return *parse_fixed(text, 3);
}
Money usd(const char* text) {
    return *parse_fixed(text, kMoneyExp);
}

Bar bar(std::int64_t minute, const char* o, const char* h, const char* l, const char* c) {
    return {minute * kMin, px(o), px(h), px(l), px(c)};
}

OrderRequest order(std::uint64_t id, Side side, OrderKind kind, const char* price, const char* q) {
    return {id, 1, side, kind, px(price), qty(q)};
}

struct Fixture {
    Instrument info = btc();
    Sim sim{{&info, 1}, {.initial_cash = 10'000 * kUsd}};
    std::vector<ExecReport> out;

    std::vector<ExecReport> take() { return std::exchange(out, {}); }
};

} // namespace

// ---- 整数运算 ----

TEST(Money, MulDivRoundsHalfAwayFromZero) {
    EXPECT_EQ(mul_div_round(5, 1, 10), 1); // 0.5 → 1
    EXPECT_EQ(mul_div_round(4, 1, 10), 0);
    EXPECT_EQ(mul_div_round(-5, 1, 10), -1); // −0.5 → −1
    EXPECT_EQ(mul_div_round(-4, 1, 10), 0);
    EXPECT_EQ(mul_div_round(15, 1, 10), 2);
    // 中间值超过 int64 也没关系，只要结果放得下
    EXPECT_EQ(mul_div_round(4'000'000'000'000'000'000, 4, 8), 2'000'000'000'000'000'000);
    EXPECT_THROW(mul_div_round(4'000'000'000'000'000'000, 4, 1), std::overflow_error);
    EXPECT_THROW(mul_div_round(1, 1, 0), std::invalid_argument);
}

TEST(Money, NotionalIsExact) {
    EXPECT_EQ(notional(px("67123.1"), 1, qty("0.015"), 3), usd("1006.8465"));
    EXPECT_EQ(notional(px("67123.1"), 1, -qty("0.015"), 3), -usd("1006.8465"));
    EXPECT_THROW(notional(1, 5, 1, 4), std::invalid_argument); // 5 + 4 > 8，会丢精度
    EXPECT_THROW(notional(std::numeric_limits<std::int64_t>::max(), 0, 2, 0), std::overflow_error);
}

// 手续费和资金费的算法是「名义价值 × 费率，四舍五入到 10^-8」。
// 期望值由 Python 的 Decimal（任意精度十进制）独立算出，不是用这里的代码反推的。
TEST(Money, FeeMatchesIndependentDecimalArithmetic) {
    struct Case {
        std::int64_t price, qty, rate, expected;
    };
    const Case cases[] = {
        {808019, -1, 10000, -808019},     {71517, -123, 1, -880},
        {1442305, -7, -37519, 37879689},  {1016165, 99999, 20000, 203230967670},
        {266627, -123, 17000, -55751706}, {1837171, -123, 10000, -225972033},
        {972179, -1, -5000, 486090},      {291854, 1, 20000, 583708},
        {836752, -1, 123457, -10330289},  {1508898, 123, -37519, -696331832},
        {121018, 123, 50000, 74426070},   {1193257, 1, 1, 119},
    };
    for (const auto& c : cases)
        EXPECT_EQ(mul_div_round(notional(c.price, 1, c.qty, 3), c.rate, kMoneyOne), c.expected)
            << c.price << " " << c.qty << " " << c.rate;
}

// ---- 主动单 ----

TEST(Ioc, FillsAtNextOpenPlusSlippageWithTakerFee) {
    Fixture f;
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "50100.0", "0.100"), 0, f.out);
    EXPECT_EQ(f.take().at(0).status, OrderStatus::New);

    f.sim.on_bar(1, bar(0, "50000.0", "50050.0", "49950.0", "50020.0"), f.out);
    auto r = f.take();
    ASSERT_EQ(r.size(), 1u);
    // 开盘 50000，滑点 2 个基点 = 10，成交 50010.0
    EXPECT_EQ(r[0].status, OrderStatus::Filled);
    EXPECT_EQ(r[0].fill_price, px("50010.0"));
    EXPECT_EQ(r[0].fill_qty, qty("0.100"));
    EXPECT_FALSE(r[0].is_maker);
    EXPECT_EQ(r[0].ts_ns, 0);
    // 名义 5001，吃单费 0.05% = 2.5005
    EXPECT_EQ(r[0].fee, usd("2.5005"));
    EXPECT_EQ(f.sim.position(1), qty("0.100"));
    EXPECT_EQ(f.sim.cash(), usd("10000") - usd("5001") - usd("2.5005"));
    // 权益按收盘价 50020 计：持仓值 5002
    EXPECT_EQ(f.sim.equity(), usd("10000") - usd("5001") - usd("2.5005") + usd("5002"));
    EXPECT_EQ(f.sim.open_orders(), 0u);
}

TEST(Ioc, SellSlipsDownward) {
    Fixture f;
    f.sim.submit(order(1, Side::Sell, OrderKind::Ioc, "49000.0", "0.100"), 0, f.out);
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    EXPECT_EQ(f.out.back().fill_price, px("49990.0"));
    EXPECT_EQ(f.sim.position(1), -qty("0.100"));
}

TEST(Ioc, SlippedPriceIsRoundedAgainstUsToTheTick) {
    Fixture f;
    f.info.tick = 5; // tick 0.5
    Sim sim{{&f.info, 1}, {.initial_cash = 10'000 * kUsd}};
    sim.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "0.100"), 0, f.out);
    sim.submit(order(2, Side::Sell, OrderKind::Ioc, "40000.0", "0.100"), 0, f.out);
    sim.on_bar(1, bar(0, "50001.5", "50001.5", "50001.5", "50001.5"), f.out);
    // 买：50001.5 × 1.0002 = 50011.5003，哪怕只多出 0.0003 也往上取到下一个 tick：50012.0
    // 卖：50001.5 × 0.9998 = 49991.4997，往下取到 49991.0
    EXPECT_EQ(f.out[2].fill_price, px("50012.0"));
    EXPECT_EQ(f.out[3].fill_price, px("49991.0"));

    f.out.clear();
    f.info.slippage = 30'000; // 3 个基点：买 50016.50045，卖 49986.49955
    f.info.tick = 20;         // tick 2.0：买往上取到 50018.0，卖往下取到 49986.0
    Sim sim2{{&f.info, 1}, {.initial_cash = 10'000 * kUsd}};
    sim2.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "0.100"), 0, f.out);
    sim2.submit(order(2, Side::Sell, OrderKind::Ioc, "40000.0", "0.100"), 0, f.out);
    sim2.on_bar(1, bar(0, "50001.5", "50001.5", "50001.5", "50001.5"), f.out);
    EXPECT_EQ(f.out[2].fill_price, px("50018.0"));
    EXPECT_EQ(f.out[3].fill_price, px("49986.0"));
}

// 成交价永远不比「开盘价 × (1 ± 滑点)」对我们更有利，而且离它不到一个 tick。
TEST(Ioc, FillPriceIsNeverBetterThanTheExactSlippedPrice) {
    for (std::int64_t tick : {1, 5, 10})
        for (std::int64_t open = 300'000; open < 300'400; open += tick) {
            Fixture f;
            f.info.tick = tick;
            f.info.slippage = 33'333; // 除不尽
            Sim sim{{&f.info, 1}, {.initial_cash = 10'000 * kUsd}};
            sim.submit({1, 1, Side::Buy, OrderKind::Ioc, 400'000, 100}, 0, f.out);
            sim.submit({2, 1, Side::Sell, OrderKind::Ioc, 200'000, 100}, 0, f.out);
            sim.on_bar(1, {0, open, open, open, open}, f.out);
            __int128 buy = static_cast<__int128>(f.out[2].fill_price) * kMoneyOne;
            __int128 sell = static_cast<__int128>(f.out[3].fill_price) * kMoneyOne;
            __int128 buy_exact = static_cast<__int128>(open) * (kMoneyOne + 33'333);
            __int128 sell_exact = static_cast<__int128>(open) * (kMoneyOne - 33'333);
            __int128 step = static_cast<__int128>(tick) * kMoneyOne;
            ASSERT_GE(buy, buy_exact) << open;
            ASSERT_LT(buy - step, buy_exact) << open;
            ASSERT_LE(sell, sell_exact) << open;
            ASSERT_GT(sell + step, sell_exact) << open;
        }
}

TEST(Ioc, CanceledWhenSlippedPriceIsWorseThanTheProtectionPrice) {
    Fixture f;
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "50009.9", "0.100"), 0,
                 f.out); // 成交价会是 50010.0
    f.sim.submit(order(2, Side::Buy, OrderKind::Ioc, "50010.0", "0.100"), 0,
                 f.out); // 刚好等于，能成交
    f.take();
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    auto r = f.take();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].status, OrderStatus::Canceled);
    EXPECT_EQ(r[1].status, OrderStatus::Filled);
    EXPECT_EQ(f.sim.position(1), qty("0.100"));
    EXPECT_EQ(f.sim.open_orders(), 0u); // 没成交的主动单不留在场上
}

TEST(NoLookahead, OrderIsNotMatchedAgainstABarThatStartedBeforeIt) {
    Fixture f;
    // 第 0 分钟中途（30 秒）提交。第 0 分钟这根 K 线不能用来撮合它。
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "0.100"), kMin / 2, f.out);
    f.sim.submit(order(2, Side::Buy, OrderKind::PostOnly, "49000.0", "0.100"), kMin / 2, f.out);
    f.take();
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "48000.0", "50000.0"), f.out);
    EXPECT_TRUE(f.take().empty());
    f.sim.on_bar(1, bar(1, "50000.0", "50000.0", "48000.0", "50000.0"), f.out);
    EXPECT_EQ(f.take().size(), 2u);
}

// ---- 挂单 ----

TEST(PostOnly, FillsOnlyWhenPriceTradesStrictlyThrough) {
    Fixture f;
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    f.sim.submit(order(1, Side::Buy, OrderKind::PostOnly, "49900.0", "0.100"), kMin, f.out);
    f.sim.submit(order(2, Side::Sell, OrderKind::PostOnly, "50100.0", "0.100"), kMin, f.out);
    f.take();

    // 最低价刚好碰到 49900、最高价刚好碰到 50100：不算成交（排在我们前面的单子可能还没吃完）
    f.sim.on_bar(1, bar(1, "50000.0", "50100.0", "49900.0", "50000.0"), f.out);
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.sim.open_orders(), 2u);

    // 多穿一个 tick：成交，按挂单价，收挂单费，时间记在这根 K 线结束
    f.sim.on_bar(1, bar(2, "50000.0", "50100.1", "49899.9", "50000.0"), f.out);
    auto r = f.take();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].fill_price, px("49900.0"));
    EXPECT_TRUE(r[0].is_maker);
    EXPECT_EQ(r[0].fee, usd("0.998")); // 4990 × 0.02%
    EXPECT_EQ(r[0].ts_ns, 3 * kMin);
    EXPECT_EQ(r[1].fill_price, px("50100.0"));
    EXPECT_EQ(f.sim.position(1), 0);
    // 低买高卖赚 20，减两笔挂单费
    EXPECT_EQ(f.sim.cash(), usd("10000") + usd("20") - usd("0.998") - usd("1.002"));
}

TEST(PostOnly, FillsAtItsOwnPriceEvenWhenTheBarGapsThrough) {
    Fixture f;
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    f.sim.submit(order(1, Side::Buy, OrderKind::PostOnly, "49900.0", "0.100"), kMin, f.out);
    f.take();
    f.sim.on_bar(1, bar(1, "49000.0", "49000.0", "48000.0", "48500.0"), f.out); // 直接跳空到下面
    EXPECT_EQ(f.take().at(0).fill_price, px("49900.0"));
}

TEST(PostOnly, RejectedWhenItWouldCrossTheEstimatedBook) {
    Fixture f;
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    EXPECT_EQ(f.sim.bbo(1).bid, px("49999.9"));
    EXPECT_EQ(f.sim.bbo(1).ask, px("50000.1"));
    f.sim.submit(order(1, Side::Buy, OrderKind::PostOnly, "50000.1", "0.100"), kMin,
                 f.out); // 碰到卖一
    f.sim.submit(order(2, Side::Sell, OrderKind::PostOnly, "49999.9", "0.100"), kMin,
                 f.out); // 碰到买一
    f.sim.submit(order(3, Side::Buy, OrderKind::PostOnly, "50000.0", "0.100"), kMin,
                 f.out); // 在价差里面，可以
    auto r = f.take();
    EXPECT_EQ(r[0].reason, RejectReason::WouldCross);
    EXPECT_EQ(r[1].reason, RejectReason::WouldCross);
    EXPECT_EQ(r[2].status, OrderStatus::New);
}

TEST(Cancel, RemovesARestingOrderAndRejectsUnknownOnes) {
    Fixture f;
    f.sim.submit(order(1, Side::Buy, OrderKind::PostOnly, "49900.0", "0.100"), 0, f.out);
    f.sim.cancel(1, 1, f.out);
    f.sim.cancel(1, 2, f.out);
    auto r = f.take();
    EXPECT_EQ(r[1].status, OrderStatus::Canceled);
    EXPECT_EQ(r[2].reason, RejectReason::UnknownOrder);
    f.sim.on_bar(1, bar(1, "49000.0", "49000.0", "48000.0", "48500.0"), f.out);
    EXPECT_TRUE(f.take().empty());
}

// ---- 下单校验 ----

TEST(Submit, RejectsOrdersThatBreakTheTradingRules) {
    Fixture f;
    f.info.tick = 5;
    f.info.lot = 10;
    Sim sim{{&f.info, 1}, {.initial_cash = 0}};
    auto reason = [&](OrderRequest o) {
        f.out.clear();
        sim.submit(o, 0, f.out);
        return f.out.at(0).reason;
    };
    auto ok = order(1, Side::Buy, OrderKind::PostOnly, "50000.0", "0.010");
    auto with = [&](auto change) {
        auto o = ok;
        change(o);
        return o;
    };
    EXPECT_EQ(reason(with([](auto& o) { o.instrument_id = 9; })), RejectReason::UnknownInstrument);
    EXPECT_EQ(reason(with([](auto& o) { o.price = 500001; })),
              RejectReason::BadPrice); // 不是 0.5 的倍数
    EXPECT_EQ(reason(with([](auto& o) { o.price = 0; })), RejectReason::BadPrice);
    EXPECT_EQ(reason(with([](auto& o) { o.qty = 15; })), RejectReason::BadQty); // 不是 0.010 的倍数
    EXPECT_EQ(reason(with([](auto& o) { o.qty = -10; })), RejectReason::BadQty);
    EXPECT_EQ(reason(with([](auto& o) { o.price = 50000; })),
              RejectReason::BelowMinNotional); // 5000.0 × 0.01 = 50 < 100
    EXPECT_EQ(reason(ok), RejectReason::None);
    EXPECT_EQ(reason(ok), RejectReason::DuplicateId);
}

// ---- 资金费 ----

TEST(Funding, LongsPayWhenTheRateIsPositive) {
    Fixture f;
    EXPECT_EQ(f.sim.on_funding(1, 10'000, px("50000.0")), 0); // 没有持仓
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "0.100"), 0, f.out);
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    Money before = f.sim.cash();
    // 持仓 0.1 × 标记价 50000 = 5000，费率 0.01% → 付 0.5
    EXPECT_EQ(f.sim.on_funding(1, 10'000, px("50000.0")), usd("0.5"));
    EXPECT_EQ(f.sim.cash(), before - usd("0.5"));
    // 费率为负：多头收钱
    EXPECT_EQ(f.sim.on_funding(1, -10'000, px("50000.0")), -usd("0.5"));
    EXPECT_EQ(f.sim.funding_paid(), 0);
}

TEST(Funding, ShortsReceiveWhenTheRateIsPositive) {
    Fixture f;
    f.sim.submit(order(1, Side::Sell, OrderKind::Ioc, "40000.0", "0.100"), 0, f.out);
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    EXPECT_EQ(f.sim.on_funding(1, 10'000, px("50000.0")), -usd("0.5"));
}

// ---- 成本倍数 ----

TEST(Config, FeeAndSlippageMultipliersScaleCosts) {
    Fixture f;
    Sim sim{{&f.info, 1},
            {.initial_cash = 10'000 * kUsd, .fee_mult_bp = 20'000, .slip_mult_bp = 5'000}};
    sim.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "0.100"), 0, f.out);
    sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    EXPECT_EQ(f.out[1].fill_price, px("50005.0")); // 滑点减半：1 个基点
    EXPECT_EQ(f.out[1].fee, usd("5.0005"));        // 手续费翻倍：5000.5 × 0.1%
}

// ---- 账本的守恒 ----

// 随机下一串主动单，最后全部平掉。这时没有持仓，权益就等于现金，而且：
//   现金 = 初始资金 + Σ卖出金额 − Σ买入金额 − Σ手续费
// 右边用回报里的数字自己加一遍，必须和账本一分不差。
TEST(Ledger, CashEqualsInitialPlusFlowsMinusFeesAfterRandomTrading) {
    Fixture f;
    std::mt19937_64 rng(7);
    std::uniform_int_distribution<int> price(300'000, 900'000), size(1, 50), coin(0, 1);
    Money flows = 0, fees = 0;
    std::uint64_t id = 0;
    for (int minute = 0; minute < 2'000; ++minute) {
        auto side = coin(rng) ? Side::Buy : Side::Sell;
        f.sim.submit({++id, 1, side, OrderKind::Ioc, side == Side::Buy ? 10'000'000 : 100'000,
                      size(rng) * 10},
                     minute * kMin, f.out);
        std::int64_t p = price(rng);
        f.sim.on_bar(1, {minute * kMin, p, p, p, p}, f.out);
    }
    std::int64_t pos = f.sim.position(1);
    if (pos != 0) {
        f.sim.submit({++id, 1, pos > 0 ? Side::Sell : Side::Buy, OrderKind::Ioc,
                      pos > 0 ? 100'000 : 10'000'000, std::abs(pos)},
                     2'000 * kMin, f.out);
        f.sim.on_bar(1, {2'000 * kMin, 500'000, 500'000, 500'000, 500'000}, f.out);
    }
    int fills = 0;
    for (const auto& r : f.out)
        if (r.status == OrderStatus::Filled) {
            ++fills;
            Money value = notional(r.fill_price, 1, r.fill_qty, 3);
            flows += r.side == Side::Sell ? value : -value;
            fees += r.fee;
        }
    EXPECT_EQ(f.sim.position(1), 0);
    EXPECT_EQ(f.sim.cash(), 10'000 * kUsd + flows - fees);
    EXPECT_EQ(f.sim.equity(), f.sim.cash());
    EXPECT_EQ(f.sim.fees_paid(), fees);
    EXPECT_GE(fills, 2'000); // 每张单都成交了，不是被拒绝掉的
}

// 同一个价格买进再卖出：只亏手续费和两次滑点，一分不多。
TEST(Ledger, RoundTripAtAFlatPriceLosesExactlyFeesAndSlippage) {
    Fixture f;
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "60000.0", "1.000"), 0, f.out);
    f.sim.on_bar(1, bar(0, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    f.sim.submit(order(2, Side::Sell, OrderKind::Ioc, "40000.0", "1.000"), kMin, f.out);
    f.sim.on_bar(1, bar(1, "50000.0", "50000.0", "50000.0", "50000.0"), f.out);
    // 买 50010、卖 49990：滑点亏 20；手续费 25.005 + 24.995 = 50
    EXPECT_EQ(f.sim.equity(), usd("10000") - usd("20") - usd("50"));
}

// ---- 品种信息 ----

TEST(Refdata, LoadsFromJsonWithoutGoingThroughFloats) {
    auto path = (std::filesystem::temp_directory_path() / "quant_refdata_test.json").string();
    std::ofstream(path)
        << R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp","symbol":"BTCUSDT","price_exp":1,"qty_exp":3,
        "tick":"0.1","lot":"0.001","min_notional":"100","maker_fee":"0.0002","taker_fee":"0.0005",
        "slippage":"0.0002"}]})";
    auto list = load_refdata(path);
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0].tick, 1);
    EXPECT_EQ(list[0].lot, 1);
    EXPECT_EQ(list[0].min_notional, 100 * kUsd);
    EXPECT_EQ(list[0].maker_fee, 20'000);
    EXPECT_EQ(list[0].taker_fee, 50'000);
    EXPECT_EQ(list[0].half_spread_ticks, 1);

    std::ofstream(path)
        << R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp","symbol":"X","price_exp":1,"qty_exp":3,
        "tick":"0.15","lot":"0.001","min_notional":"100","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0"}]})";
    EXPECT_THROW(load_refdata(path), std::invalid_argument); // 0.15 用 1 位小数表示不了

    // 场所和类型缺一个，或者类型不认识，都不能放过去
    for (const char* head : {R"("kind":"perp",)", R"("venue":"binance_um",)",
                             R"("venue":"binance_um","kind":"future",)"}) {
        std::ofstream(path) << R"({"instruments":[{"id":1,)" << head
                            << R"("symbol":"X","price_exp":1,"qty_exp":3,"tick":"0.1","lot":"0.001",
            "min_notional":"100","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0"}]})";
        EXPECT_ANY_THROW(load_refdata(path)) << head;
    }
    std::remove(path.c_str());
}

TEST(Refdata, PoolNeedsItsOwnFields) {
    auto path = (std::filesystem::temp_directory_path() / "quant_refdata_pool_test.json").string();
    std::string head = R"({"instruments":[{"id":3,"venue":"uniswap_v3_arb","kind":"spot",
        "symbol":"WETHUSDC_500","price_exp":4,"qty_exp":4,"tick":"0.0001","lot":"0.0001",
        "min_notional":"1","maker_fee":"0","taker_fee":"0.0005","slippage":"0")";
    std::ofstream(path) << head << R"(,"pool":{"base_decimals":18,"quote_decimals":6,
        "gas_units":300000,"max_impact":"0.001"}}]})";
    auto i = load_refdata(path).at(0);
    EXPECT_EQ(i.kind, Kind::Spot);
    EXPECT_EQ(i.pool.gas_units, 300'000);
    EXPECT_EQ(i.pool.max_impact, 100'000);
    std::ofstream(path) << head << "}]}";
    EXPECT_ANY_THROW(load_refdata(path)); // 池子的参数一个都不能少
    std::remove(path.c_str());
}

TEST(Refdata, ValidateRejectsInconsistentInstruments) {
    auto bad = [](auto change) {
        Instrument i = btc();
        change(i);
        EXPECT_THROW(validate(i), std::invalid_argument);
    };
    validate(btc());
    bad([](auto& i) { i.price_exp = 6; }); // 6 + 3 > 8
    bad([](auto& i) { i.tick = 0; });
    bad([](auto& i) { i.lot = -1; });
    bad([](auto& i) { i.taker_fee = -1; });
    bad([](auto& i) { i.half_spread_ticks = 0; });
    bad([](auto& i) { i.kind = Kind::Spot; }); // 现货没给池子的参数
}

// ---- 池子 ----
// 期望的数量由 Python 的独立实现（research/chain/v3math.py）算出，不是从这里抄回去的。

namespace {

Instrument weth() {
    Instrument i;
    i.id = 3;
    i.symbol = "WETHUSDC_500";
    i.kind = Kind::Spot;
    i.price_exp = i.qty_exp = 4;
    i.tick = i.lot = 1;
    i.min_notional = kUsd;
    i.taker_fee = 50'000; // 0.05%
    i.pool = {
        .base_decimals = 18, .quote_decimals = 6, .gas_units = 300'000, .max_impact = 100'000};
    return i;
}

// 价格恒为 3000，区间内流动性 4e17，gas 价 0.1 gwei：一笔 gas = 30 万 × 0.1 gwei × 3000 = 0.09 美元
struct PoolFixture {
    Instrument info = weth();
    Sim sim;
    std::vector<ExecReport> out;
    std::uint64_t next_id = 1;

    explicit PoolFixture(Config c = {.initial_cash = 1'000'000 * kUsd}) : sim({&info, 1}, c) {
        sim.on_bar(3, flat(0), out);
    }
    static Bar flat(std::int64_t minute) {
        return {minute * kMin, 30'000'000, 30'000'000, 30'000'000, 30'000'000, 4e17, 100'000'000};
    }
    // 在第 minute 分钟开始时下单，由这一分钟的 K 线成交
    ExecReport trade(Side side, std::int64_t limit, std::int64_t q, Bar b) {
        out.clear();
        sim.submit({next_id++, 3, side, OrderKind::Ioc, limit, q}, b.open_time_ns, out);
        sim.on_bar(3, b, out);
        return out.back();
    }
};

} // namespace

TEST(Pool, CashMatchesTheContractToTheLastUnit) {
    PoolFixture f;
    auto buy = f.trade(Side::Buy, 30'150'000, 10'000, f.flat(1)); // 买 1 WETH
    EXPECT_EQ(buy.status, OrderStatus::Filled);
    EXPECT_EQ(buy.fill_qty, 10'000);
    EXPECT_EQ(f.sim.cash(), usd("1000000") - usd("3001.911805") - usd("0.09"));
    EXPECT_EQ(buy.fill_price, 30'004'109); // 3001.911805 × 0.9995，往不利的方向取整
    EXPECT_EQ(buy.fee, usd("3001.911805") - usd("3000.4109") + usd("0.09"));
    EXPECT_EQ(f.sim.position(3), 10'000);

    Money before = f.sim.cash();
    auto sell = f.trade(Side::Sell, 29'850'000, 10'000, f.flat(2));
    EXPECT_EQ(f.sim.cash() - before, usd("2998.089674") - usd("0.09"));
    EXPECT_EQ(sell.fill_price, 29'995'894); // 2998.089674 ÷ 0.9995
    EXPECT_EQ(f.sim.position(3), 0);
    EXPECT_EQ(f.sim.gas_paid(), usd("0.18"));
    EXPECT_EQ(f.sim.equity(), usd("1000000") + buy.fill_qty * (sell.fill_price - buy.fill_price) -
                                  f.sim.fees_paid());
}

TEST(Pool, StressMultipliersMakeItWorse) {
    PoolFixture slip({.initial_cash = 1'000'000 * kUsd, .slip_mult_bp = 20'000});
    slip.trade(Side::Buy, 30'150'000, 10'000, slip.flat(1));
    EXPECT_EQ(slip.sim.cash(), usd("1000000") - usd("3002.322971") - usd("0.09")); // 流动性减半

    PoolFixture one, two({.initial_cash = 1'000'000 * kUsd, .fee_mult_bp = 20'000});
    one.trade(Side::Buy, 30'150'000, 10'000, one.flat(1));
    two.trade(Side::Buy, 30'150'000, 10'000, two.flat(1));
    EXPECT_EQ(two.sim.fees_paid(), 2 * one.sim.fees_paid()); // 池子手续费和 gas 都翻倍
}

// 成交用的是上一分钟收盘时的流动性。这一分钟收盘的流动性是未来，不能用。
TEST(Pool, UsesTheStateBeforeTheOrderNotAfter) {
    PoolFixture f;
    Bar b = f.flat(1);
    b.liquidity = 1;
    f.trade(Side::Buy, 30'150'000, 10'000, b);
    EXPECT_EQ(f.sim.cash(), usd("1000000") - usd("3001.911805") - usd("0.09"));
}

TEST(Pool, RefusesOrdersThatMoveThePriceTooFar) {
    PoolFixture f;
    // 上限 10 个基点：3.6 WETH 推动 9.87，3.7 WETH 推动 10.14
    EXPECT_EQ(f.trade(Side::Buy, 30'150'000, 36'000, f.flat(1)).status, OrderStatus::Filled);
    auto r = f.trade(Side::Buy, 30'150'000, 37'000, f.flat(2));
    EXPECT_EQ(r.reason, RejectReason::ImpactTooLarge);
    EXPECT_EQ(f.sim.impact_rejects(), 1u);
    EXPECT_EQ(f.sim.position(3), 36'000);
    // 熔断平仓的单不拦，只看保护价
    f.trade(Side::Buy, 30'150'000, 10'000, f.flat(2));
    EXPECT_EQ(f.trade(Side::Sell, 29'850'000, 46'000, f.flat(2)).reason,
              RejectReason::ImpactTooLarge);
    f.out.clear();
    f.sim.submit({.cl_id = 99,
                  .instrument_id = 3,
                  .side = Side::Sell,
                  .kind = OrderKind::Ioc,
                  .price = 29'850'000,
                  .qty = 46'000,
                  .reduce_only = true},
                 2 * kMin, f.out);
    f.sim.on_bar(3, f.flat(2), f.out);
    EXPECT_EQ(f.out.back().status, OrderStatus::Filled);
    EXPECT_EQ(f.sim.position(3), 0);
    // 大到区间里的流动性都不够，也是拒绝，不是崩溃
    EXPECT_EQ(f.trade(Side::Buy, 30'150'000, 3'000'000, f.flat(3)).reason,
              RejectReason::ImpactTooLarge);
}

TEST(Pool, RevertCostsGasAndTradesNothing) {
    PoolFixture f;
    Bar spike = f.flat(1);
    spike.high = 30'150'001; // 这一分钟里最高价越过保护价一个最小变动
    auto r = f.trade(Side::Buy, 30'150'000, 10'000, spike);
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_EQ(r.fee, usd("0.09"));
    EXPECT_EQ(f.sim.position(3), 0);
    EXPECT_EQ(f.sim.cash(), usd("1000000") - usd("0.09"));

    spike.high = 30'150'000; // 刚好等于保护价，不算越过
    spike.open_time_ns = 2 * kMin;
    EXPECT_EQ(f.trade(Side::Buy, 30'150'000, 10'000, spike).status, OrderStatus::Filled);

    // 价格没动，但保护价没给手续费和冲击留出余量：总共要付 3001.91，最多肯付 3001.90
    EXPECT_EQ(f.trade(Side::Buy, 30'019'000, 10'000, f.flat(3)).status, OrderStatus::Canceled);
    EXPECT_EQ(f.trade(Side::Buy, 30'019'200, 10'000, f.flat(4)).status, OrderStatus::Filled);
    EXPECT_EQ(f.trade(Side::Sell, 29'981'000, 10'000, f.flat(5)).status, OrderStatus::Canceled);
    EXPECT_EQ(f.trade(Side::Sell, 29'980'800, 10'000, f.flat(6)).status, OrderStatus::Filled);
    EXPECT_EQ(f.sim.reverts(), 3u);
}

TEST(Pool, NoShortingNoBorrowingNoRestingOrders) {
    PoolFixture f({.initial_cash = 3'000 * kUsd});
    EXPECT_EQ(f.trade(Side::Sell, 29'850'000, 1, f.flat(1)).reason, RejectReason::BelowMinNotional);
    EXPECT_EQ(f.trade(Side::Sell, 29'850'000, 10, f.flat(1)).reason,
              RejectReason::InsufficientFunds);
    // 3000 美元按保护价 3015 买不起 1 个
    EXPECT_EQ(f.trade(Side::Buy, 30'150'000, 10'000, f.flat(2)).reason,
              RejectReason::InsufficientFunds);
    EXPECT_EQ(f.trade(Side::Buy, 30'150'000, 9'950, f.flat(3)).status, OrderStatus::Filled);
    EXPECT_GT(f.sim.cash(), 0);
    f.out.clear();
    f.sim.submit({99, 3, Side::Sell, OrderKind::PostOnly, 30'150'000, 100}, 4 * kMin, f.out);
    EXPECT_EQ(f.out.back().reason, RejectReason::PoolHasNoBook);
}

TEST(Pool, CannotShareOneCashAccountWithPerps) {
    Instrument both[] = {btc(), weth()};
    EXPECT_THROW(Sim(both, {}), std::invalid_argument);
}

// ---- 实时盘口（模拟盘） ----

TEST(Quote, IocFillsAtTheOtherSidePlusSlippage) {
    Fixture f;
    f.sim.on_quote(1, {px("50000.0"), px("50000.1")}, 5, f.out);
    f.sim.submit(order(1, Side::Buy, OrderKind::Ioc, "50100.0", "0.010"), 6, f.out);
    f.take();
    f.sim.on_quote(1, f.sim.bbo(1), 6, f.out);
    auto r = f.take();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].status, OrderStatus::Filled);
    EXPECT_FALSE(r[0].is_maker);
    EXPECT_EQ(r[0].ts_ns, 6);
    EXPECT_EQ(r[0].fill_price, px("50010.2")); // 50000.1 × 1.0002 = 50010.10002，往贵的方向取整
    // 保护价不够：不成交
    f.sim.submit(order(2, Side::Buy, OrderKind::Ioc, "50010.1", "0.010"), 7, f.out);
    f.take();
    f.sim.on_quote(1, f.sim.bbo(1), 7, f.out);
    EXPECT_EQ(f.take().at(0).status, OrderStatus::Canceled);
    EXPECT_EQ(f.sim.position(1), qty("0.010"));
}

TEST(Quote, RestingOrderNeedsThePriceToGoThrough) {
    Fixture f;
    f.sim.on_quote(1, {px("50000.0"), px("50000.1")}, 5, f.out);
    f.sim.submit(order(1, Side::Buy, OrderKind::PostOnly, "50000.0", "0.010"), 6, f.out);
    f.take();
    f.sim.on_quote(1, {px("49999.9"), px("50000.0")}, 7, f.out); // 只碰到
    EXPECT_TRUE(f.take().empty());
    f.sim.on_quote(1, {px("49999.8"), px("49999.9")}, 8, f.out); // 越过去了
    auto r = f.take();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_TRUE(r[0].is_maker);
    EXPECT_EQ(r[0].fill_price, px("50000.0")); // 按挂单价，不占更好的价
    f.sim.submit(order(2, Side::Sell, OrderKind::PostOnly, "49999.8", "0.010"), 9, f.out);
    EXPECT_EQ(f.take().at(0).reason, RejectReason::WouldCross); // 按实时盘口判断
}

TEST(Quote, RestoreBringsBackMoneyPositionsAndMark) {
    Fixture f;
    f.sim.set_mark(1, px("50000.0"));
    f.sim.on_quote(1, {px("50000.0"), px("50000.1")}, 5, f.out);
    f.sim.submit(order(1, Side::Sell, OrderKind::Ioc, "49000.0", "0.010"), 6, f.out);
    f.sim.on_quote(1, f.sim.bbo(1), 6, f.out);
    f.sim.on_funding(1, 10'000, px("50000.0"));
    Fixture g;
    std::vector<Sim::Holding> held{{1, f.sim.position(1), f.sim.mark(1)}};
    g.sim.restore(f.sim.cash(), f.sim.fees_paid(), f.sim.funding_paid(), held);
    EXPECT_EQ(g.sim.equity(), f.sim.equity());
    EXPECT_EQ(g.sim.fees_paid(), f.sim.fees_paid());
    EXPECT_EQ(g.sim.funding_paid(), f.sim.funding_paid());
    held[0].instrument_id = 9;
    EXPECT_THROW(g.sim.restore(0, 0, 0, held), std::invalid_argument);
    // 结算消息晚到：按当时的持仓计，不是现在的
    EXPECT_EQ(g.sim.on_funding(1, 10'000, px("50000.0"), 0), 0);
}

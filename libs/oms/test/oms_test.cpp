#include "quant/oms/oms.hpp"

#include <cstdint>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "quant/sim/sim.hpp"

using namespace quant::core;
using namespace quant::oms;
using quant::risk::CircuitState;
using quant::risk::Verdict;

namespace {

constexpr Money kUsd = kMoneyOne;
constexpr std::int64_t kSec = 1'000'000'000, kMin = 60 * kSec;
constexpr std::uint32_t kStart = 1'800'000'000;
constexpr std::uint64_t kIdBase = static_cast<std::uint64_t>(kStart) << 32;

Instrument btc() {
    Instrument i;
    i.id = 1;
    i.symbol = "BTCUSDT";
    i.price_exp = 1;
    i.qty_exp = 3;
    i.tick = i.lot = 1;
    i.min_notional = 100 * kUsd;
    i.maker_fee = 20'000;
    i.taker_fee = 50'000;
    i.slippage = 20'000;
    return i;
}

Config config() {
    Config c;
    c.start_sec = kStart;
    c.capital = 10'000 * kUsd;
    c.rebalance_threshold = 50 * kUsd; // 资金的 0.5%
    c.limits.instruments[1] = {.max_order_notional = 50'000 * kUsd,
                               .max_order_qty = 1'000'000,
                               .max_position_notional = 50'000 * kUsd};
    c.limits.price_band = 2'000'000;
    c.limits.strategy_max_gross = c.limits.account_max_gross = 50'000 * kUsd;
    c.limits.max_leverage_bp = 30'000;
    c.limits.strategy_orders_per_window = c.limits.venue_orders_per_window = 100;
    c.limits.stale_after_ns = 10 * kMin;
    c.limits.max_consecutive_rejects = 3;
    return c;
}

// 行情：买一 49999.9、卖一 50000.1、标记 50000.0。0.001 个 = 50 美元，资金 1 万，所以 weight 0.5 =
// 0.1 个。
struct Fixture {
    Instrument info;
    quant::risk::OrderWindow window{10 * kSec};
    Oms oms;
    std::vector<Command> out;

    // live：和交易进程一样，几个策略共用一个场所的频率。不给就是回测。
    explicit Fixture(Config c = config(), bool live = false, Instrument i = btc())
        : info(std::move(i)), oms({&info, 1}, std::move(c), nullptr, live ? &window : nullptr) {
        oms.on_market(1, 499'999, 500'001, 500'000, 0);
        oms.on_equity(10'000 * kUsd);
    }
    std::vector<Command> take() { return std::exchange(out, {}); }
    // 定时器走到这一刻。实盘会来查单，都答「还在走」；返回其余的命令。
    std::vector<Command> tick(const OrderRequest& o, std::int64_t now) {
        oms.on_timer(now, out);
        auto c = take();
        if (std::erase_if(c, [](const Command& x) { return x.kind == Command::Kind::Query; }))
            report(o, OrderStatus::New, now);
        return c;
    }
    Command only() {
        auto c = take();
        EXPECT_EQ(c.size(), 1u);
        return c.empty() ? Command{} : c[0];
    }
    void report(const OrderRequest& o, OrderStatus status, std::int64_t now,
                std::int64_t fill_qty = 0, RejectReason reason = RejectReason::None) {
        ExecReport r;
        r.cl_id = o.cl_id;
        r.instrument_id = o.instrument_id;
        r.status = status;
        r.side = o.side;
        r.reason = reason;
        r.fill_qty = fill_qty;
        r.fill_price = o.price;
        oms.on_report(r, now, out);
    }
};

} // namespace

// ---- 目标仓位 → 数量 ----

TEST(Sizing, WeightTimesCapitalTimesLeverageOverPrice) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto c = f.only();
    EXPECT_EQ(c.kind, Command::Kind::New);
    EXPECT_EQ(c.order.cl_id, kIdBase | 1);
    EXPECT_EQ(c.order.side, Side::Buy);
    EXPECT_EQ(c.order.kind, OrderKind::PostOnly);
    EXPECT_EQ(c.order.price, 499'999); // 挂在买一
    EXPECT_EQ(c.order.qty, 100);       // 5000 美元 ÷ 50000 = 0.1
    EXPECT_EQ(f.oms.live_order_state(1), State::PendingNew);

    auto cfg = config();
    cfg.leverage_bp = 20'000; // 2 倍杠杆：同样的 weight 数量翻倍
    Fixture g(cfg);
    g.oms.on_target(1, -0.5, 0, g.out);
    c = g.only();
    EXPECT_EQ(c.order.side, Side::Sell);
    EXPECT_EQ(c.order.price, 500'001); // 挂在卖一
    EXPECT_EQ(c.order.qty, 200);
}

// 现货：没有挂单，直接兑换；亏过钱以后目标跟着权益缩小，按保护价成交也付得起。
TEST(Sizing, SpotNeverRestsAndNeverSpendsMoreThanItHas) {
    Instrument info = btc();
    info.kind = Kind::Spot;
    info.pool = {
        .base_decimals = 18, .quote_decimals = 6, .gas_units = 1, .max_impact = kMoneyOne / 1000};
    for (Money equity : {20'000 * kUsd, 10'000 * kUsd, 8'000 * kUsd, 0 * kUsd}) {
        Oms oms({&info, 1}, config());
        std::vector<Command> out;
        oms.on_market(1, 499'999, 500'001, 500'000, 0);
        oms.on_equity(equity);
        oms.on_target(1, 1.0, 0, out);
        if (equity == 0) {
            EXPECT_TRUE(out.empty());
            continue;
        }
        ASSERT_EQ(out.size(), 1u);
        EXPECT_EQ(out[0].order.kind, OrderKind::Ioc);
        Money worst = notional(out[0].order.price, 1, out[0].order.qty, 3);
        EXPECT_LE(worst, equity);
        // 赚了钱也只用初始资金那么多，和永续的口径一致；亏了就用剩下的，误差在一个最小单位内
        Money want = std::min<Money>(equity, 10'050 * kUsd);
        EXPECT_GT(worst, want - 60 * kUsd);
    }
}

TEST(Sizing, QuantityIsTruncatedTowardZeroToTheLot) {
    Fixture f;
    f.oms.on_target(1, 0.50499, 0, f.out); // 5049.9 美元 ÷ 50 = 100.998 个最小单位
    EXPECT_EQ(f.only().order.qty, 100);
    Fixture g;
    g.oms.on_target(1, -0.50499, 0, g.out);
    EXPECT_EQ(g.only().order.qty, 100);
}

TEST(Sizing, SmallDifferencesAreLeftAlone) {
    Fixture f;                            // 阈值 max(50, 最小名义 100) = 100 美元 = 2 个最小单位
    f.oms.on_target(1, 0.0050, 0, f.out); // 50 美元
    EXPECT_TRUE(f.take().empty());
    f.oms.on_target(1, 0.0099, 0, f.out); // 99 美元 → 取整后 1 个最小单位 = 50 美元
    EXPECT_TRUE(f.take().empty());
    f.oms.on_target(1, 0.0100, 0, f.out); // 100 美元，不小于阈值
    EXPECT_EQ(f.only().order.qty, 2);
}

TEST(Sizing, NoOrdersWithoutMarketData) {
    Instrument info = btc();
    Oms oms({&info, 1}, config());
    std::vector<Command> out;
    oms.on_target(1, 0.5, 0, out);
    oms.on_timer(kMin, out);
    EXPECT_TRUE(out.empty());
}

TEST(Sizing, PositionWeightIsTheInverseOfSizing) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::Filled, 1, 100);
    EXPECT_EQ(f.oms.position(1), 100);
    EXPECT_EQ(f.oms.position_weight(1), 0.5);
}

// 真实回测里出现过：从满仓多翻到满仓空，一张单的名义超过单笔上限，被风控反复拒绝，
// 连续 10 次后策略被降到只许减仓，之后再也调不了仓。大单应该按上限切成几笔。
TEST(Sizing, OrdersLargerThanThePerOrderLimitAreSliced) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    cfg.leverage_bp = 30'000;
    cfg.limits.instruments[1].max_order_notional = 10'000 * kUsd; // 保护价 50250.1 时最多 0.199 个
    Fixture f(cfg);
    f.oms.on_equity(100'000 * kUsd);
    f.oms.on_target(1, 0.5, 0, f.out); // 目标 0.3 个 = 15000 美元
    auto first = f.only().order;
    EXPECT_EQ(first.qty, 199);
    EXPECT_LE(notional(first.price, 1, first.qty, 3), 10'000 * kUsd);
    f.report(first, OrderStatus::Filled, 0, 199);
    auto second = f.only().order; // 剩下的紧接着下
    EXPECT_EQ(second.qty, 101);
    f.report(second, OrderStatus::Filled, 0, 101);
    EXPECT_EQ(f.oms.position(1), 300);
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().risk_rejects, 0u);

    cfg.limits.instruments[1].max_order_notional = 50'000 * kUsd;
    cfg.limits.instruments[1].max_order_qty = 120; // 数量上限同样会切
    Fixture g(cfg);
    g.oms.on_equity(100'000 * kUsd);
    g.oms.on_target(1, -0.5, 0, g.out);
    EXPECT_EQ(g.only().order.qty, 120);
}

// 回测每分钟才看一次，看不出这个问题；实盘每秒看几次，切小的挂单不能每次都撤了重挂。
TEST(Sizing, ASlicedPassiveOrderIsLeftToWork) {
    auto cfg = config();
    cfg.limits.instruments[1].max_order_qty = 60;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out); // 要 100，先挂 60
    auto o = f.only().order;
    EXPECT_EQ(o.qty, 60);
    f.report(o, OrderStatus::New, 0);
    for (int t = 1; t < 20; ++t)
        f.oms.on_timer(t * kSec, f.out);
    f.report(o, OrderStatus::PartiallyFilled, 19 * kSec, 10);
    f.oms.on_timer(19 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_target(1, 0.2, 19 * kSec, f.out); // 只要 40 了，还差 30，挂着 50：太多
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
}

// ---- 先挂单后吃单 ----

TEST(Passive, RequotesAfterTwentySecondsThenCrossesAtTheDeadline) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto first = f.only().order;
    f.report(first, OrderStatus::New, 0);
    EXPECT_EQ(f.oms.live_order_state(1), State::New);

    f.oms.on_timer(19 * kSec, f.out);
    EXPECT_TRUE(f.take().empty()); // 还没到 20 秒

    f.oms.on_market(1, 500'099, 500'101, 500'100, 20 * kSec); // 盘口上移
    f.oms.on_timer(20 * kSec, f.out);
    auto c = f.only();
    EXPECT_EQ(c.kind, Command::Kind::Cancel);
    EXPECT_EQ(c.order.cl_id, first.cl_id);
    EXPECT_EQ(f.oms.live_order_state(1), State::PendingCancel);

    f.report(first, OrderStatus::Canceled, 20 * kSec); // 撤掉之后立刻按新盘口重挂
    auto second = f.only().order;
    EXPECT_EQ(second.cl_id, kIdBase | 2);
    EXPECT_EQ(second.kind, OrderKind::PostOnly);
    EXPECT_EQ(second.price, 500'099);
    f.report(second, OrderStatus::New, 20 * kSec);

    // 第 120 秒是这次执行的截止时间：撤掉挂单，改成吃单
    f.oms.on_timer(120 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(second, OrderStatus::Canceled, 120 * kSec);
    auto third = f.only().order;
    EXPECT_EQ(third.kind, OrderKind::Ioc);
    // 保护价 = 卖一 50010.1 × 1.005 = 50260.1505，往下取整到 50260.1
    EXPECT_EQ(third.price, 502'601);
    EXPECT_EQ(third.qty, 100);
}

TEST(Passive, PartialFillsUpdateThePositionAndKeepTheOrderWorking) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.report(o, OrderStatus::PartiallyFilled, 1, 40);
    EXPECT_EQ(f.oms.position(1), 40);
    EXPECT_EQ(f.oms.live_order_state(1), State::PartiallyFilled);
    EXPECT_TRUE(f.take().empty()); // 剩下 60 还挂着，正是还差的数量，不用动

    f.report(o, OrderStatus::Filled, 2, 60);
    EXPECT_EQ(f.oms.position(1), 100);
    EXPECT_FALSE(f.oms.live_order_state(1));
    EXPECT_TRUE(f.take().empty()); // 到位了
    f.oms.on_timer(10 * kMin, f.out);
    EXPECT_TRUE(f.take().empty());
}

TEST(Passive, ANewTargetCancelsTheWorkingOrderAndReplacesIt) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.oms.on_target(1, 0.5, 1 * kSec, f.out); // 同样的目标：什么都不做
    EXPECT_TRUE(f.take().empty());

    f.oms.on_target(1, -0.5, 2 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(o, OrderStatus::PartiallyFilled, 2 * kSec, 30); // 撤单在路上时又成交了 30
    EXPECT_EQ(f.oms.position(1), 30);
    f.report(o, OrderStatus::Canceled, 2 * kSec);
    auto next_order = f.only().order;
    EXPECT_EQ(next_order.side, Side::Sell);
    EXPECT_EQ(next_order.qty, 130); // 从 +30 到 −100
}

TEST(Passive, FillThatArrivesBeforeTheAckIsAccepted) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::Filled, 0, 100); // 没收到确认，成交先到
    EXPECT_EQ(f.oms.position(1), 100);
    EXPECT_EQ(f.oms.counters().unexpected_reports, 0u);
}

// ---- 直接吃单 ----

TEST(Immediate, SendsAnIocWithAProtectionPrice) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg);
    f.oms.on_target(1, -0.5, 0, f.out);
    auto o = f.only().order;
    EXPECT_EQ(o.kind, OrderKind::Ioc);
    // 买一 49999.9 × 0.995 = 49749.9005，往上取整到 49750.0
    EXPECT_EQ(o.price, 497'500);
}

// 保护价永远不超出带宽：买价 <= 卖一 × (1 + band)，卖价 >= 买一 × (1 − band)，而且离边界不到一个
// tick。
TEST(Immediate, ProtectionPriceNeverExceedsTheBand) {
    for (std::int64_t tick : {1, 5, 10})
        for (std::int64_t ask = 300'000; ask < 300'400; ask += tick) {
            auto cfg = config();
            cfg.algo = Algo::Immediate;
            cfg.cross_band = 333'333; // 特意选一个除不尽的带宽
            for (double w : {0.5, -0.5}) {
                Fixture f(cfg);
                f.info.tick = tick;
                Oms oms({&f.info, 1}, cfg);
                std::int64_t bid = ask - tick;
                oms.on_market(1, bid, ask, ask, 0);
                oms.on_equity(10'000 * kUsd);
                oms.on_target(1, w, 0, f.out);
                auto o = f.only().order;
                ASSERT_EQ(o.price % tick, 0);
                // 用 128 位整数直接比较 price × 10^8 和 盘口 × (10^8 ± band)
                __int128 lhs = static_cast<__int128>(o.price) * kMoneyOne;
                if (w > 0) {
                    __int128 limit = static_cast<__int128>(ask) * (kMoneyOne + cfg.cross_band);
                    ASSERT_LE(lhs, limit) << ask;
                    ASSERT_GT(lhs + static_cast<__int128>(tick) * kMoneyOne, limit) << ask;
                } else {
                    __int128 limit = static_cast<__int128>(bid) * (kMoneyOne - cfg.cross_band);
                    ASSERT_GE(lhs, limit) << bid;
                    ASSERT_LT(lhs - static_cast<__int128>(tick) * kMoneyOne, limit) << bid;
                }
            }
        }
}

TEST(Immediate, AnIocThatDidNotFillIsRetriedOnlyAfterTheCooldown) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.report(o, OrderStatus::Canceled, 0); // 价格跑出了保护价
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(59 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(60 * kSec, f.out);
    EXPECT_EQ(f.only().order.cl_id, kIdBase | 2);
}

// ---- 被拒绝 ----

TEST(Reject, VenueRejectIsNotRetriedAtTheSameInstant) {
    Fixture f;
    f.oms.on_target(1, 0.5, 5, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::Rejected, 5, 0, RejectReason::WouldCross);
    EXPECT_TRUE(f.take().empty()); // 同一时刻不重试，否则会和交易所来回空转
    EXPECT_EQ(f.oms.counters().venue_rejects, 1u);
    f.oms.on_timer(6, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::New);
}

// 张张被拒，多半是仓位和我们记的不一样了。一直发的话总有一张在途，对账就没法比。
TEST(Reject, RepeatedVenueRejectsSlowDownOnlyWhenLive) {
    for (bool live : {true, false}) {
        SCOPED_TRACE(live);
        Config c = config();
        c.algo = Algo::Immediate;
        Fixture f(c, live);
        std::int64_t now = 1;
        f.oms.on_target(1, 0.5, now, f.out);
        // 当场被拒，没在路上待过：不到 10 张，下一个事件就再试。没再发，only 会报错
        auto reject = [&](int times, RejectReason why = RejectReason::None) {
            for (int i = 0; i < times; ++i) {
                f.report(f.only().order, OrderStatus::Rejected, now, 0, why);
                f.oms.on_timer(++now, f.out);
            }
        };
        reject(12, RejectReason::WouldCross); // 盘口动得快，不算
        reject(9);
        auto o = f.only().order;
        f.report(o, OrderStatus::New, now); // 收下过一张，哪怕没成交就撤了，也重新数
        f.report(o, OrderStatus::Canceled, now);
        f.oms.on_timer(now += c.retry_ns, f.out);
        reject(9);
        f.report(f.only().order, OrderStatus::Filled, now, 1); // 成交了当然也是
        reject(9);
        f.report(f.only().order, OrderStatus::Rejected, now); // 连续第 10 张
        f.oms.on_timer(now + 1, f.out);
        EXPECT_EQ(f.out.size(), live ? 0u : 1u); // 回测照旧，下一个事件就再试
        if (!live)
            continue;
        for (int i = 0; i < 2; ++i) { // 之后每 15 秒试一张
            f.oms.on_timer(now + 15 * kSec - 1, f.out);
            EXPECT_TRUE(f.out.empty());
            now += 15 * kSec;
            f.oms.on_timer(now, f.out);
            f.report(f.only().order, OrderStatus::Rejected, now);
        }
    }
}

// 品种多、单子要排队的时候，每一张都在路上很久。歇的时间跟着它走，才总有一段时间没有单在途。
TEST(Reject, TheWaitAfterAVenueRejectGrowsWithTheTimeInFlight) {
    for (bool live : {true, false}) {
        SCOPED_TRACE(live);
        Config c = config();
        c.algo = Algo::Immediate;
        Fixture f(c, live);
        std::int64_t now = 1;
        f.oms.on_target(1, 0.5, now, f.out);
        // 在路上待了 2 秒才被拒，再过 wait 才发下一张。没再发，only 会报错
        auto reject = [&](std::int64_t wait, RejectReason why = RejectReason::None) {
            const auto o = f.only().order;
            f.report(o, OrderStatus::Rejected, now += 2 * kSec, 0, why);
            now += live ? wait : 1; // 回测照旧
            f.oms.on_timer(now - 1, f.out);
            EXPECT_TRUE(f.out.empty());
            f.oms.on_timer(now, f.out);
        };
        reject(1, RejectReason::WouldCross); // 盘口动得快，马上重新挂
        for (int s : {2, 4, 6, 8, 10, 12, 14, 15, 15, 15, 15})
            reject(s * kSec);
        EXPECT_EQ(f.only().kind, Command::Kind::New);
    }
}

TEST(Reject, AdoptForgetsEarlierVenueRejects) {
    Config c = config();
    c.algo = Algo::Immediate;
    Fixture f(c, true);
    std::int64_t now = 1;
    for (int i = 0; i < 10; ++i) {
        f.oms.on_target(1, 0.5, now, f.out);
        f.report(f.only().order, OrderStatus::Rejected, now++);
    }
    f.oms.adopt(1, 0); // 重新以交易所为准
    f.oms.on_target(1, 0.5, now, f.out);
    f.report(f.only().order, OrderStatus::Rejected, now);
    f.oms.on_timer(now + 1, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::New); // 只被拒过这一张，不用等 15 秒
}

// 行情断了照样不许加仓，但不算策略在乱下单：行情回来之后要能接着交易。
TEST(Reject, StaleMarketDataNeverForcesReduceOnly) {
    Fixture f;
    f.oms.on_target(1, 0.5, 20 * kMin, f.out); // 上一次行情在 0 分，过期时间是 10 分钟
    for (int m = 21; m < 40; ++m)
        f.oms.on_timer(m * kMin, f.out);
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().last_risk_verdict, Verdict::StaleMarketData);
    EXPECT_GT(f.oms.counters().risk_rejects, 3u);
    EXPECT_EQ(f.oms.state(), CircuitState::Active);

    f.oms.on_market(1, 499'999, 500'001, 500'000, 40 * kMin);
    f.oms.on_timer(40 * kMin, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::New);
}

TEST(Reject, RiskRejectsAreCountedAndEventuallyForceReduceOnly) {
    auto cfg = config();
    cfg.limits.instruments[1].max_order_qty = 0; // 连一个最小下单量都不许：没法切小，只能拒绝
    cfg.retry_ns = kSec;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out);
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().risk_rejects, 1u);
    EXPECT_EQ(f.oms.counters().last_risk_verdict, Verdict::OrderTooLarge);
    EXPECT_EQ(f.oms.state(), CircuitState::Active);

    f.oms.on_timer(kSec / 2, f.out); // 冷却时间内不重试
    EXPECT_EQ(f.oms.counters().risk_rejects, 1u);
    f.oms.on_timer(1 * kSec, f.out);
    f.oms.on_timer(2 * kSec, f.out);
    EXPECT_EQ(f.oms.counters().risk_rejects, 3u);
    EXPECT_EQ(f.oms.state(), CircuitState::ReduceOnly); // 连续 3 次

    // 放宽限额也不会自动恢复；人工 resume 之后才行，而且订单号没有被拒绝的那几次占掉
    f.oms.resume();
    EXPECT_EQ(f.oms.state(), CircuitState::Active);
}

// 几十个币里有一个下不了单，不能让整个策略从此只许减仓。
TEST(Reject, OneBadInstrumentPausesOnlyItself) {
    auto cfg = config();
    cfg.limits.instruments[2] = cfg.limits.instruments[1];
    cfg.limits.instruments[2].max_order_qty = 0;
    cfg.algo = Algo::Immediate;
    cfg.retry_ns = kSec;
    Instrument two[] = {btc(), btc()};
    two[1].id = 2;
    Oms oms(two, cfg);
    std::vector<Command> out;
    for (std::uint32_t id : {1u, 2u})
        oms.on_market(id, 499'999, 500'001, 500'000, 0);
    oms.on_equity(10'000 * kUsd);
    oms.on_target(2, 0.3, 0, out);
    for (int s = 1; s < 20; ++s)
        oms.on_timer(s * kSec, out);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(oms.counters().risk_rejects, 3u); // 第 3 次之后不再试
    EXPECT_EQ(oms.counters().pauses, 1u);
    EXPECT_EQ(oms.state(), CircuitState::Active);

    oms.on_target(1, 0.3, 20 * kSec, out); // 另一个照常加仓
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].order.instrument_id, 1u);

    oms.on_target(2, 0.3, 21 * kSec, out); // 目标没变，继续停着
    EXPECT_EQ(oms.counters().risk_rejects, 3u);
    oms.on_target(2, 0.2, 22 * kSec, out); // 目标变了，再试
    EXPECT_EQ(oms.counters().risk_rejects, 4u);
}

TEST(Sizing, OnlyOrdersThatShrinkThePositionAreReduceOnly) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out);
    auto c = f.only();
    EXPECT_FALSE(c.order.reduce_only); // 开仓
    f.report(c.order, OrderStatus::Filled, 0, 100);
    f.take();
    f.oms.on_target(1, 0.2, kSec, f.out);
    c = f.only();
    EXPECT_TRUE(c.order.reduce_only); // 减到一半
    f.report(c.order, OrderStatus::Filled, kSec, 60);
    f.take();
    f.oms.on_target(1, -0.2, 2 * kSec, f.out);
    c = f.only();
    EXPECT_EQ(c.order.qty, 80);
    EXPECT_FALSE(c.order.reduce_only); // 反手：穿过零，带了标记就开不出空头
    f.report(c.order, OrderStatus::Filled, 2 * kSec, 80);
    f.take();
    f.oms.on_target(1, 0, 3 * kSec, f.out);
    EXPECT_TRUE(f.only().order.reduce_only); // 平空头
}

TEST(Reject, OrderRateLimitUsesASlidingWindow) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    cfg.limits.strategy_orders_per_window = 2; // 10 秒内最多 2 张
    cfg.retry_ns = 1;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out);
    f.report(f.only().order, OrderStatus::Canceled, 0); // 第 0 秒的单没成交
    f.oms.on_timer(1 * kSec, f.out);
    f.report(f.only().order, OrderStatus::Canceled, 1 * kSec); // 第 1 秒的单也没成交

    f.oms.on_timer(2 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().last_risk_verdict, Verdict::StrategyRate);
    f.oms.on_timer(9 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(10 * kSec, f.out); // 第 0 秒那张滑出 10 秒的窗口
    EXPECT_EQ(f.only().kind, Command::Kind::New);
}

// ---- 超时和查单 ----

TEST(Timeout, MissingReportTriggersAQueryAndTheAnswerRestoresTheOrder) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.oms.on_timer(4 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(5 * kSec, f.out);
    auto c = f.only();
    EXPECT_EQ(c.kind, Command::Kind::Query);
    EXPECT_EQ(c.order.cl_id, o.cl_id);
    EXPECT_EQ(f.oms.live_order_state(1), State::Unknown);
    EXPECT_EQ(f.oms.counters().timeouts, 1u);

    f.report(o, OrderStatus::New, 6 * kSec); // 查到了：单子其实挂上了
    EXPECT_EQ(f.oms.live_order_state(1), State::New);
    EXPECT_EQ(f.oms.state(), CircuitState::Active);
}

TEST(Timeout, OrderThatTheVenueNeverSawForcesReduceOnly) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.oms.on_timer(5 * kSec, f.out);
    f.take();
    f.oms.on_not_found(o.cl_id, 6 * kSec, f.out);
    EXPECT_FALSE(f.oms.live_order_state(1));
    EXPECT_EQ(f.oms.state(), CircuitState::ReduceOnly);
    f.oms.on_timer(7 * kSec, f.out);
    EXPECT_TRUE(f.take().empty()); // 加仓的单发不出去了
}

// ---- 熔断 ----

TEST(Circuit, HaltedCancelsWorkingOrdersAndSendsNothingNew) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.oms.escalate(CircuitState::Halted, 1 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(o, OrderStatus::Canceled, 1 * kSec);
    f.oms.on_timer(10 * kMin, f.out);
    f.oms.on_target(1, 0.9, 10 * kMin, f.out);
    EXPECT_TRUE(f.take().empty());

    f.oms.escalate(CircuitState::Active, 11 * kMin, f.out); // 只能变严，不能靠这个恢复
    EXPECT_EQ(f.oms.state(), CircuitState::Halted);
}

TEST(Circuit, FlattenClosesThePositionImmediatelyAndIgnoresNewTargets) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::Filled, 0, 100);
    f.oms.escalate(CircuitState::Flatten, 1 * kSec, f.out);
    auto close = f.only().order;
    EXPECT_EQ(close.kind, OrderKind::Ioc); // 不挂单，直接吃
    EXPECT_EQ(close.side, Side::Sell);
    EXPECT_EQ(close.qty, 100);
    f.report(close, OrderStatus::New, 1 * kSec); // 交易所说收到了：等它成交，不能撤自己的平仓单
    f.oms.on_timer(2 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.report(close, OrderStatus::Filled, 2 * kSec, 100);
    EXPECT_EQ(f.oms.position(1), 0);
    f.oms.on_target(1, 0.5, 2 * kSec, f.out);
    f.oms.on_timer(10 * kMin, f.out);
    EXPECT_TRUE(f.take().empty());
}

// 平仓时，方向和数量都对、但还在挂着等的单也要撤，换成马上吃的。
TEST(Circuit, FlattenReplacesARestingCloseWithAnAggressiveOne) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    f.report(f.only().order, OrderStatus::Filled, 0, 100);
    f.oms.on_target(1, 0.0, 1 * kSec, f.out);
    const auto resting = f.only().order;
    EXPECT_EQ(resting.kind, OrderKind::PostOnly);
    f.report(resting, OrderStatus::New, 1 * kSec);
    f.oms.escalate(CircuitState::Flatten, 2 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(resting, OrderStatus::Canceled, 2 * kSec);
    EXPECT_EQ(f.only().order.kind, OrderKind::Ioc);
}

// 吃单不会「挂太久」。链上先授权再兑换，二十秒没结果很正常；撤掉的话兑换就不发了，还要再等一轮冷却。
TEST(Circuit, AnAggressiveOrderIsNeverPulledForBeingOld) {
    Fixture f(config(), true);
    f.oms.adopt(1, 100);
    f.oms.escalate(CircuitState::Flatten, 1 * kSec, f.out);
    auto close = f.only().order;
    f.report(close, OrderStatus::New, 1 * kSec);
    EXPECT_TRUE(f.tick(close, 1 * kSec + config().requote_ns).empty());
    EXPECT_TRUE(f.tick(close, 50 * kSec).empty());
    // 前两张都没吃到，各等一分钟。第三张发出时，离开始平仓已经超过一次执行的截止时间
    f.report(close, OrderStatus::Canceled, 60 * kSec);
    f.oms.on_timer(120 * kSec, f.out);
    close = f.only().order;
    f.report(close, OrderStatus::Canceled, 121 * kSec);
    f.oms.on_timer(181 * kSec, f.out);
    close = f.only().order;
    f.report(close, OrderStatus::New, 181 * kSec);
    EXPECT_TRUE(f.tick(close, 182 * kSec).empty());

    // 没有熔断也一样：到了截止时间改成吃单的那一张
    Fixture g(config(), true);
    g.oms.on_target(1, 0.5, 0, g.out);
    const auto resting = g.only().order;
    g.report(resting, OrderStatus::New, 0);
    g.oms.on_timer(120 * kSec, g.out);
    EXPECT_EQ(g.only().kind, Command::Kind::Cancel);
    g.report(resting, OrderStatus::Canceled, 120 * kSec);
    const auto cross = g.only().order;
    ASSERT_EQ(cross.kind, OrderKind::Ioc);
    g.report(cross, OrderStatus::New, 120 * kSec);
    EXPECT_TRUE(g.tick(cross, 121 * kSec).empty());
    EXPECT_TRUE(g.tick(cross, 150 * kSec).empty());
}

// 上面这些只改实盘。回测照老规矩：不查单；二十秒没结果就撤；撤掉以后不管为什么都等一分钟。
// 改了的话，已有的回测结果全都会变，而入库的基准只有一小段，不一定碰得到。
TEST(Circuit, TheBacktestKeepsItsOldRulesForAggressiveOrders) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg);
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.oms.on_timer(19 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(20 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(o, OrderStatus::Canceled, 20 * kSec);
    f.oms.on_timer(80 * kSec - 1, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(80 * kSec, f.out);
    o = f.only().order;

    f.report(o, OrderStatus::New, 80 * kSec);
    f.oms.on_target(1, 0.6, 81 * kSec, f.out); // 主意变了
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(o, OrderStatus::Canceled, 82 * kSec);
    f.oms.on_timer(142 * kSec - 1, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(142 * kSec, f.out);
    EXPECT_EQ(f.only().order.qty, 120);
}

// 开始平仓时有一张加仓的吃单在途。它没成交不是因为价格，平仓不能替它等那一分钟。
TEST(Circuit, FlattenDoesNotWaitOutTheCooldownOfTheOrderBeforeIt) {
    Instrument info = btc();
    info.kind = Kind::Spot;
    info.pool = {
        .base_decimals = 18, .quote_decimals = 6, .gas_units = 1, .max_impact = kMoneyOne / 1000};
    for (const bool pulled : {true, false}) {
        Fixture f(config(), true, info);
        f.oms.adopt(1, 50);
        f.oms.on_target(1, 0.5, 0, f.out);
        const auto add = f.only().order;
        EXPECT_FALSE(add.reduce_only);
        if (pulled)
            f.report(add, OrderStatus::New, 0);
        f.oms.escalate(CircuitState::Flatten, 1 * kSec, f.out);
        if (pulled) // 交易所收到了：我们撤
            EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
        else // 还没有回音：等它，结果它自己没成交
            EXPECT_TRUE(f.take().empty());
        f.report(add, OrderStatus::Canceled, 2 * kSec);
        const auto close = f.only().order; // 马上
        EXPECT_EQ(close.side, Side::Sell);
        EXPECT_EQ(close.qty, 50);
        EXPECT_TRUE(close.reduce_only); // 平仓的现货单带着它，池子的冲击上限就不拦
        // 平仓单自己没吃到，还是隔一分钟再试
        f.report(close, OrderStatus::Canceled, 3 * kSec);
        f.oms.on_timer(62 * kSec, f.out);
        EXPECT_TRUE(f.take().empty());
        f.oms.on_timer(63 * kSec, f.out);
        EXPECT_EQ(f.only().order.qty, 50);
    }
    // 平时的卖出不带
    Fixture f(config(), true, info);
    f.oms.adopt(1, 50);
    f.oms.on_target(1, 0.0, 0, f.out);
    EXPECT_FALSE(f.only().order.reduce_only);
}

TEST(Circuit, ReduceOnlyStillAllowsClosing) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::Filled, 0, 100);
    f.oms.escalate(CircuitState::ReduceOnly, 1 * kSec, f.out);
    f.oms.on_target(1, 0.9, 2 * kSec, f.out); // 加仓：被风控挡住
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().last_risk_verdict, Verdict::ReduceOnly);
    f.oms.on_target(1, 0.0, 3 * kSec, f.out); // 平仓：可以
    EXPECT_EQ(f.only().order.side, Side::Sell);
}

// ---- 对不上的回报 ----

TEST(Reports, UnexpectedOnesAreCountedAndIgnored) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    auto stranger = o;
    stranger.cl_id = 999;
    f.report(stranger, OrderStatus::Filled, 0, 100); // 不认识的订单号
    EXPECT_EQ(f.oms.position(1), 0);
    EXPECT_EQ(f.oms.counters().unexpected_reports, 1u);

    f.report(o, OrderStatus::Filled, 1, 100);
    f.report(o, OrderStatus::Filled, 2, 100); // 重复的成交回报：订单已经结束，不能再加一次仓位
    EXPECT_EQ(f.oms.position(1), 100);
    EXPECT_EQ(f.oms.counters().unexpected_reports, 2u);

    f.report(o, OrderStatus::Rejected, 3, 0,
             RejectReason::UnknownOrder); // 撤一张已结束的单：正常，不计
    EXPECT_EQ(f.oms.counters().unexpected_reports, 2u);
}

// ---- 订单号 ----

TEST(OrderId, StrategiesStartedInTheSameSecondNeverCollide) {
    std::set<std::uint64_t> seen;
    for (std::uint32_t strategy : {0u, 1u, 2u, 65'535u}) {
        auto cfg = config();
        cfg.strategy_id = strategy;
        cfg.algo = Algo::Immediate;
        cfg.retry_ns = 1;
        cfg.rate_window_ns = 1;
        Fixture f(cfg);
        std::uint64_t last = 0;
        for (int i = 0; i < 70'000; ++i) { // 超过 16 位序号的上限，要进位
            f.oms.on_target(1, 0.5, i, f.out);
            f.oms.on_timer(i, f.out);
            auto o = f.only().order;
            // 策略 0 用满 32 位序号，规则和以前一样；它不和别的策略放在一个进程里
            if (strategy == 0)
                ASSERT_EQ(o.cl_id, kIdBase | static_cast<std::uint64_t>(i + 1));
            else
                ASSERT_TRUE(seen.insert(o.cl_id).second);
            ASSERT_GT(o.cl_id, last);
            last = o.cl_id;
            f.report(o, OrderStatus::Canceled, i);
        }
    }
    auto cfg = config();
    cfg.strategy_id = 65'536;
    EXPECT_THROW(Fixture{cfg}, std::invalid_argument);
}

// ---- 几个 Oms 共用一家场所 ----

TEST(Shared, VenueRateCountsEveryOmsTogether) {
    auto cfg = config();
    cfg.limits.venue_orders_per_window = 3;
    Instrument info = btc();
    quant::risk::OrderWindow venue(cfg.rate_window_ns);
    std::vector<Command> out;
    std::vector<Oms> all;
    for (std::uint32_t s = 1; s <= 4; ++s) {
        cfg.strategy_id = s;
        all.emplace_back(std::span<const Instrument>{&info, 1}, cfg, nullptr, &venue);
        all.back().on_market(1, 499'999, 500'001, 500'000, 0);
        all.back().on_equity(10'000 * kUsd);
        all.back().on_target(1, 0.5, 0, out);
    }
    EXPECT_EQ(out.size(), 3u); // 第 4 个自己一张都没发过，但场所的额度用完了
    EXPECT_EQ(all[3].counters().last_risk_verdict, Verdict::VenueRate);
    all[3].on_timer(kMin, out); // 窗口过去、冷却时间也过去之后就能发
    EXPECT_EQ(out.back().kind, Command::Kind::New);
}

TEST(Shared, OneCircuitsObjectGovernsAll) {
    quant::risk::Circuits circuits;
    Instrument info = btc();
    auto cfg = config();
    std::vector<Command> out;
    std::vector<Oms> all;
    for (std::uint32_t s = 1; s <= 2; ++s) {
        cfg.strategy_id = cfg.account_id = s;
        all.emplace_back(std::span<const Instrument>{&info, 1}, cfg, &circuits);
    }
    all[0].escalate(CircuitState::Halted, 0, out); // 策略这一级，不影响另一个
    EXPECT_EQ(all[0].state(), CircuitState::Halted);
    EXPECT_EQ(all[1].state(), CircuitState::Active);
    circuits.escalate(0, {.scope = quant::risk::Scope::All, .state = CircuitState::ReduceOnly}, 0);
    EXPECT_EQ(all[0].state(), CircuitState::Halted);
    EXPECT_EQ(all[1].state(), CircuitState::ReduceOnly);
    all[0].resume();
    EXPECT_EQ(all[0].state(), CircuitState::ReduceOnly); // 全局那一级还在
}

// ---- 只许减仓时怎么对待会加仓的目标（实盘的规则） ----

namespace {
Config clamped() {
    auto c = config();
    c.clamp_to_reduce = true;
    return c;
}
} // namespace

TEST(Clamp, AWorkingOrderThatWouldAddIsPulled) {
    Fixture f(clamped());
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.oms.escalate(CircuitState::ReduceOnly, 1, f.out);
    f.oms.on_timer(2, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(o, OrderStatus::PartiallyFilled, 3, 30); // 撤单在路上时成交的，拦不住
    f.report(o, OrderStatus::Canceled, 3);
    f.oms.on_timer(10 * kMin, f.out);
    EXPECT_TRUE(f.take().empty()); // 不会再加
    EXPECT_EQ(f.oms.counters().risk_rejects, 0u);
}

TEST(Clamp, AFlipOnlyGoesToFlat) {
    for (bool clamp : {true, false}) {
        auto cfg = clamped();
        cfg.clamp_to_reduce = clamp;
        Fixture f(cfg);
        f.oms.on_target(1, 0.5, 0, f.out);
        f.report(f.only().order, OrderStatus::Filled, 0, 100);
        f.oms.escalate(CircuitState::ReduceOnly, 1, f.out);
        f.oms.on_target(1, -0.5, 2, f.out); // 从 +100 到 −100
        if (!clamp) {                       // 回测保留的老行为：整张单被拒，多头一直留着
            EXPECT_TRUE(f.take().empty());
            continue;
        }
        auto o = f.only().order;
        EXPECT_EQ(o.side, Side::Sell);
        EXPECT_EQ(o.qty, 100); // 只平到 0
        f.report(o, OrderStatus::Filled, 3, 100);
        f.oms.on_timer(10 * kMin, f.out);
        EXPECT_TRUE(f.take().empty());
        f.oms.on_market(1, 499'999, 500'001, 500'000, 10 * kMin);
        f.oms.resume(); // 恢复之后接着走到原来的目标
        f.oms.on_timer(10 * kMin, f.out);
        EXPECT_EQ(f.only().order.qty, 100);
    }
}

// 翻仓的吃单在途时切到只许减仓：撤掉换成只平到零的那一张，不用替旧单等冷却。
TEST(Clamp, AnIocThatWouldFlipIsReplacedAtOnce) {
    auto cfg = clamped();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg, true);
    f.oms.adopt(1, 100);
    f.oms.on_target(1, -0.5, 0, f.out);
    const auto flip = f.only().order;
    EXPECT_EQ(flip.qty, 200);
    f.report(flip, OrderStatus::New, 1);
    f.oms.escalate(CircuitState::ReduceOnly, 2, f.out);
    f.oms.on_timer(2, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(flip, OrderStatus::Canceled, 3);
    const auto close = f.only().order;
    EXPECT_EQ(close.side, Side::Sell);
    EXPECT_EQ(close.qty, 100);
}

// 除息前半小时交易所不收加仓的单。不等它拒：连着被拒会触发熔断。
TEST(Clamp, AnInstrumentTheVenueOnlyLetsUsReduceWaitsWithoutBeingRejected) {
    Fixture f; // 回测的配置，clamp_to_reduce 是 false
    f.oms.on_target(1, 0.5, 0, f.out);
    auto first = f.only();
    f.report(first.order, OrderStatus::New, 0);
    f.report(first.order, OrderStatus::PartiallyFilled, 1, 40); // 要买 100，先成交 40
    f.oms.set_gate(1, Gate::ReduceOnly);
    f.oms.on_timer(2, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel); // 还挂着的那张会加仓，撤掉
    f.report(first.order, OrderStatus::Canceled, 3);
    for (std::int64_t now = kMin; now < 30 * kMin; now += kMin) {
        f.oms.on_market(1, 499'999, 500'001, 500'000, now);
        f.oms.on_timer(now, f.out);
    }
    EXPECT_TRUE(f.take().empty());
    EXPECT_EQ(f.oms.counters().risk_rejects, 0u);
    EXPECT_EQ(f.oms.state(), CircuitState::Active);

    f.oms.on_target(1, -0.5, 30 * kMin, f.out); // 要反手：先平到 0
    auto close = f.only();
    EXPECT_EQ(close.order.side, Side::Sell);
    EXPECT_EQ(close.order.qty, 40);
    EXPECT_TRUE(close.order.reduce_only);
    f.report(close.order, OrderStatus::New, 30 * kMin);
    f.report(close.order, OrderStatus::Filled, 30 * kMin + 1, 40);
    EXPECT_TRUE(f.take().empty());

    f.oms.set_gate(1, Gate::Open); // 放开以后，目标还在，自己接着做完
    f.oms.on_timer(31 * kMin, f.out);
    auto open = f.only();
    EXPECT_EQ(open.order.side, Side::Sell);
    EXPECT_EQ(open.order.qty, 100);
}

// 除息那一刻：挂着的撤掉，减仓也不发。只有熔断平仓不等。
TEST(Clamp, AClosedInstrumentSendsNothingUnlessTheCircuitFlattens) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto first = f.only();
    f.report(first.order, OrderStatus::New, 0);
    f.report(first.order, OrderStatus::PartiallyFilled, 1, 40);
    f.oms.set_gate(1, Gate::Closed);
    f.oms.on_timer(2, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel);
    f.report(first.order, OrderStatus::Canceled, 3);
    f.oms.on_target(1, 0, 4, f.out); // 要平仓也先等着
    f.oms.on_timer(kMin, f.out);
    EXPECT_TRUE(f.take().empty());

    f.oms.set_gate(1, Gate::Open);
    f.oms.on_timer(kMin + 1, f.out);
    auto close = f.only();
    EXPECT_EQ(close.order.side, Side::Sell);
    EXPECT_EQ(close.order.qty, 40);
    f.report(close.order, OrderStatus::New, kMin + 1);

    f.oms.set_gate(1, Gate::Closed);
    f.oms.escalate(CircuitState::Flatten, kMin + 2, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel); // 挂单换成吃单
    f.report(close.order, OrderStatus::Canceled, kMin + 3);
    auto flatten = f.only();
    EXPECT_EQ(flatten.order.kind, OrderKind::Ioc);
    EXPECT_EQ(flatten.order.qty, 40);
}

TEST(Clamp, StaleMarketDataBehavesLikeReduceOnlyAndClearsByItself) {
    Fixture f(clamped());
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.report(o, OrderStatus::New, 0);
    f.oms.on_md_status(1, MdStatus::State::Stale);
    f.oms.on_timer(1, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Cancel); // 盘口都不可信了，会加仓的挂单不能留
    f.report(o, OrderStatus::PartiallyFilled, 2, 40);
    f.report(o, OrderStatus::Canceled, 2);
    f.oms.on_target(1, 0.0, 3, f.out);
    EXPECT_EQ(f.only().order.side, Side::Sell); // 减仓照走
    EXPECT_EQ(f.oms.state(), CircuitState::Active);

    Fixture g(clamped());
    g.oms.on_md_status(1, MdStatus::State::Stale);
    g.oms.on_md_status(0, MdStatus::State::Ok); // 场所好了，不等于这个品种好了
    g.oms.on_target(1, 0.5, 0, g.out);
    EXPECT_TRUE(g.take().empty());
    g.oms.on_md_status(1, MdStatus::State::Ok);
    g.oms.on_timer(1, g.out);
    EXPECT_EQ(g.only().kind, Command::Kind::New);
}

// ---- 场所不可用 ----

TEST(Unavailable, NothingIsSentUntilTheVenueIsBack) {
    quant::risk::Circuits circuits;
    Instrument info = btc();
    auto cfg = clamped();
    cfg.venue = Venue::BinanceUm;
    Oms oms({&info, 1}, cfg, &circuits);
    std::vector<Command> out;
    oms.on_market(1, 499'999, 500'001, 500'000, 0);
    oms.on_equity(10'000 * kUsd);
    auto venue = [&](MdStatus::State s, std::int64_t now) {
        circuits.on_md_status({.recv_ts = now, .venue = Venue::BinanceUm, .state = s});
    };
    oms.on_target(1, 0.5, 0, out);
    ASSERT_EQ(out.size(), 1u);
    auto o = out[0].order;
    out.clear();
    venue(MdStatus::State::Unavailable, 1 * kSec);
    // 不下单、不撤单、不查单：没有回报也不算超时
    oms.on_target(1, -0.5, 2 * kSec, out);
    oms.escalate(CircuitState::Halted, 3 * kSec, out);
    for (int t = 3; t < 300; ++t)
        oms.on_timer(t * kSec, out);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(oms.counters().timeouts, 0u);

    venue(MdStatus::State::Ok, 300 * kSec);
    EXPECT_EQ(oms.state(), CircuitState::Halted); // 断线期间的人工停机还在
    oms.on_timer(300 * kSec, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].kind, Command::Kind::Query); // 马上去查那张没有回音的单
    EXPECT_EQ(oms.oldest_unknown(300 * kSec).age_ns, 0);
    out.clear();
    ExecReport ack;
    ack.cl_id = o.cl_id;
    ack.instrument_id = 1;
    ack.status = OrderStatus::New;
    oms.on_report(ack, 301 * kSec, out);
    oms.on_timer(301 * kSec, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].kind, Command::Kind::Cancel); // 查到还挂着：停机状态下撤掉
}

// 只有一个品种不可用（交易所停了这个合约）：定时之外的两条路也不能发。
TEST(Unavailable, ASingleInstrumentIsFrozenOnEveryPath) {
    Fixture f(clamped());
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    f.oms.on_md_status(1, MdStatus::State::Unavailable);
    f.report(o, OrderStatus::PartiallyFilled, 1 * kSec, 40);
    f.report(o, OrderStatus::Canceled, 1 * kSec); // 还差 60，平时会马上再挂一张
    EXPECT_TRUE(f.take().empty());
    f.oms.on_target(1, -0.5, 2 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_md_status(1, MdStatus::State::Ok);
    f.oms.on_timer(3 * kSec, f.out);
    EXPECT_EQ(f.only().order.side, Side::Sell);
}

TEST(Unavailable, ATargetReceivedDuringAnOutageDoesNotUndoAFlatten) {
    quant::risk::Circuits circuits;
    Instrument info = btc();
    auto cfg = clamped();
    cfg.venue = Venue::BinanceUm;
    Oms oms({&info, 1}, cfg, &circuits);
    std::vector<Command> out;
    oms.on_market(1, 499'999, 500'001, 500'000, 0);
    oms.on_equity(10'000 * kUsd);
    oms.adopt(1, 100);
    oms.escalate(CircuitState::Flatten, 0, out);
    ASSERT_EQ(out.size(), 1u);
    ExecReport r;
    r.cl_id = out[0].order.cl_id;
    r.instrument_id = 1;
    r.side = Side::Sell;
    r.status = OrderStatus::Canceled; // 平仓单没吃到
    oms.on_report(r, 0, out);
    out.clear();
    auto venue = [&](MdStatus::State s) {
        circuits.on_md_status({.recv_ts = 1, .venue = Venue::BinanceUm, .state = s});
    };
    venue(MdStatus::State::Unavailable);
    oms.on_target(1, 0.25, 1, out); // 目标 50，看起来也是「减仓」
    venue(MdStatus::State::Ok);
    oms.on_timer(kMin, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].order.qty, 100); // 仍然全部平掉
}

TEST(Unavailable, TimeSpentInAnOutageDoesNotAgeAnUnknownOrder) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    f.oms.on_timer(5 * kSec, f.out); // 变成 Unknown
    f.take();
    EXPECT_EQ(f.oms.oldest_unknown(15 * kSec).age_ns, 10 * kSec);
    f.oms.on_md_status(1, MdStatus::State::Unavailable);
    f.oms.on_timer(100 * kSec, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_md_status(1, MdStatus::State::Ok);
    EXPECT_EQ(f.oms.oldest_unknown(103 * kSec).age_ns, 3 * kSec);
}

TEST(Timeout, TheQueryIsRepeatedUntilSomethingComesBack) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    auto o = f.only().order;
    for (int t : {5, 10, 15}) { // 查单的回答丢了：每隔一个超时再查一次
        f.oms.on_timer(t * kSec - 1, f.out);
        EXPECT_TRUE(f.take().empty());
        f.oms.on_timer(t * kSec, f.out);
        EXPECT_EQ(f.only().kind, Command::Kind::Query);
    }
    EXPECT_EQ(f.oms.counters().timeouts, 1u); // 还是同一张单
    EXPECT_EQ(f.oms.oldest_unknown(15 * kSec).age_ns, 10 * kSec);
    EXPECT_EQ(f.oms.oldest_unknown(15 * kSec).instrument_id, 1u);
    f.report(o, OrderStatus::Filled, 16 * kSec, 100);
    EXPECT_EQ(f.oms.oldest_unknown(17 * kSec).instrument_id, 0u);
}

// 吃单收到以后一直没有结果，就是结果丢了：去查。不撤，撤不回答我们「到底成交了没有」。
TEST(Timeout, AnAcknowledgedIocWithoutAResultIsQueried) {
    auto cfg = config();
    cfg.algo = Algo::Immediate;
    Fixture f(cfg, true);
    f.oms.on_target(1, 0.5, 0, f.out);
    const auto o = f.only().order;
    f.report(o, OrderStatus::New, 1 * kSec);
    f.oms.on_timer(6 * kSec - 1, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.on_timer(6 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Query);
    f.report(o, OrderStatus::New, 7 * kSec); // 还在走
    EXPECT_EQ(f.oms.live_order_state(1), State::New);
    f.oms.on_timer(12 * kSec, f.out);
    EXPECT_EQ(f.only().kind, Command::Kind::Query);
    // 一直没有回答：算查不到状态的单，上层的风控会管
    f.oms.on_timer(40 * kSec, f.out);
    EXPECT_EQ(f.oms.oldest_unknown(40 * kSec).age_ns, 28 * kSec);

    // 挂单在场上待着是正常的，不查
    cfg.algo = Algo::PassiveThenCross;
    Fixture g(cfg, true);
    g.oms.on_target(1, 0.5, 0, g.out);
    g.report(g.only().order, OrderStatus::New, 0);
    g.oms.on_timer(19 * kSec, g.out);
    EXPECT_TRUE(g.take().empty());
}

TEST(Circuit, FlattenIgnoresTheRebalanceThreshold) {
    auto cfg = config();
    cfg.rebalance_threshold = 1'000 * kUsd;
    Fixture f(cfg);
    f.oms.adopt(1, 4); // 200 美元：低于再平衡阈值，高于最小名义 100
    f.oms.on_target(1, 0.0, 0, f.out);
    EXPECT_TRUE(f.take().empty());
    f.oms.escalate(CircuitState::Flatten, 1, f.out);
    EXPECT_EQ(f.only().order.qty, 4);
}

// ---- 接管持仓 ----

TEST(Adopt, ReplacesPositionAndForgetsOrdersAndTargets) {
    Fixture f;
    f.oms.on_target(1, 0.5, 0, f.out);
    f.take();
    f.oms.adopt(1, -70);
    EXPECT_EQ(f.oms.position(1), -70);
    EXPECT_FALSE(f.oms.live_order_state(1));
    f.oms.on_timer(10 * kMin, f.out);
    EXPECT_TRUE(f.take().empty()); // 没有新目标就不动
    EXPECT_THROW(f.oms.adopt(2, 1), std::invalid_argument);
}

// ---- 接上成交模型，端到端 ----

namespace {
struct World {
    Instrument info = btc();
    quant::sim::Sim sim{{&info, 1}, {.initial_cash = 10'000 * kUsd}};
    Oms oms{{&info, 1}, config()};
    std::vector<Command> cmds;
    std::vector<ExecReport> reports;
    int fills = 0;
    bool maker_seen = false, taker_seen = false;

    // 把 oms 的命令发给成交模型，把回报送回 oms，直到两边都没有新东西。
    void settle(std::int64_t now) {
        while (!cmds.empty() || !reports.empty()) {
            for (const auto& c : std::exchange(cmds, {})) {
                if (c.kind == Command::Kind::New)
                    sim.submit(c.order, now, reports);
                if (c.kind == Command::Kind::Cancel)
                    sim.cancel(c.order.cl_id, now, reports);
            }
            for (const auto& r : std::exchange(reports, {})) {
                if (r.status == OrderStatus::Filled) {
                    ++fills;
                    (r.is_maker ? maker_seen : taker_seen) = true;
                }
                oms.on_report(r, now, cmds);
            }
        }
    }
    // 一分钟：这根 K 线撮合 → 更新行情和权益 → 定时。now 是这一分钟的结束。
    void minute(std::int64_t m, std::int64_t open, std::int64_t high, std::int64_t low,
                std::int64_t close) {
        std::int64_t now = (m + 1) * kMin;
        sim.on_bar(1, {m * kMin, open, high, low, close}, reports);
        settle(now);
        auto q = sim.bbo(1);
        oms.on_market(1, q.bid, q.ask, close, now);
        oms.on_equity(sim.equity());
        oms.on_timer(now, cmds);
        settle(now);
    }
};
} // namespace

TEST(EndToEnd, OmsAndFillModelAgreeOnPositionsThroughPassiveAndCrossingFills) {
    World w;
    w.minute(0, 500'000, 500'000, 500'000, 500'000);

    // 目标 +0.5：在买一 49999.9 挂单；下一分钟最低到 49990.0，穿过，挂单成交
    w.oms.on_target(1, 0.5, 1 * kMin, w.cmds);
    w.settle(1 * kMin);
    EXPECT_EQ(w.sim.open_orders(), 1u);
    w.minute(1, 500'000, 500'000, 499'900, 500'000);
    EXPECT_EQ(w.sim.position(1), 100);
    EXPECT_TRUE(w.maker_seen);

    // 目标 −0.5：在卖一挂单，但价格一直不动，挂不上。两分钟后改成吃单
    w.oms.on_target(1, -0.5, 2 * kMin, w.cmds);
    w.settle(2 * kMin);
    w.minute(2, 500'000, 500'000, 500'000, 500'000); // 60 秒：撤掉重挂
    EXPECT_EQ(w.sim.position(1), 100);
    w.minute(3, 500'000, 500'000, 500'000, 500'000); // 120 秒：到截止时间，撤单并发吃单
    EXPECT_EQ(w.sim.position(1), 100);
    w.minute(4, 500'000, 500'000, 500'000, 500'000); // 吃单在这根线的开盘价成交
    EXPECT_EQ(w.sim.position(1), -100);
    EXPECT_TRUE(w.taker_seen);

    // 之后什么都不该再发生
    for (int m = 5; m < 20; ++m)
        w.minute(m, 500'000, 500'100, 499'900, 500'000);
    EXPECT_EQ(w.fills, 2);
    EXPECT_EQ(w.oms.position(1), w.sim.position(1));
    EXPECT_EQ(w.sim.open_orders(), 0u);
    EXPECT_FALSE(w.oms.live_order_state(1));
    EXPECT_EQ(w.oms.counters().unexpected_reports, 0u);
    EXPECT_EQ(w.oms.counters().risk_rejects, 0u);
    EXPECT_EQ(w.oms.position_weight(1), -0.5);
}

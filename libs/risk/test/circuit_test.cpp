#include "quant/risk/circuit.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <stdexcept>

#include <gtest/gtest.h>

using namespace quant::core;
using namespace quant::risk;
using enum CircuitState;

namespace {
constexpr auto kBn = static_cast<std::uint32_t>(Venue::BinanceUm);
constexpr auto kHl = static_cast<std::uint32_t>(Venue::Hyperliquid);

Trigger manual(Scope scope, CircuitState state) {
    return {.scope = scope, .state = state, .reason = Reason::Manual};
}
MdStatus venue_status(MdStatus::State state, std::int64_t ts, std::uint32_t instrument = 0) {
    return {.recv_ts = ts, .venue = Venue::BinanceUm, .instrument_id = instrument, .state = state};
}
} // namespace

// 两家场所、两个账户、两个策略。每一级单独设，看谁受影响。
TEST(Circuits, EachScopeReachesExactlyTheOnesInsideIt) {
    struct Case {
        Scope scope;
        std::uint32_t id;
        CircuitState bn_11, hl_12; // 策略 11 在币安账户 1，策略 12 在 Hyperliquid 账户 2
    };
    for (const auto& c :
         {Case{Scope::All, 0, Halted, Halted}, Case{Scope::Venue, kBn, Halted, Active},
          Case{Scope::Venue, kHl, Active, Halted}, Case{Scope::Account, 1, Halted, Active},
          Case{Scope::Account, 2, Active, Halted}, Case{Scope::Strategy, 11, Halted, Active},
          Case{Scope::Strategy, 12, Active, Halted},
          Case{Scope::Strategy, 1, Active, Active}}) { // 策略 1 不是账户 1
        Circuits x;
        x.escalate(c.id, manual(c.scope, Halted), 1);
        EXPECT_EQ(x.effective(Venue::BinanceUm, 1, 11), c.bn_11);
        EXPECT_EQ(x.effective(Venue::Hyperliquid, 2, 12), c.hl_12);
    }
}

// 四级、每级四种状态，256 种组合全部核对：合起来等于最严的那个。
TEST(Circuits, EffectiveIsTheStrictestOfAllFourScopes) {
    const CircuitState states[] = {Active, ReduceOnly, Halted, Flatten};
    for (auto g : states)
        for (auto v : states)
            for (auto a : states)
                for (auto s : states) {
                    Circuits x;
                    x.escalate(0, manual(Scope::All, g), 1);
                    x.escalate(kBn, manual(Scope::Venue, v), 1);
                    x.escalate(1, manual(Scope::Account, a), 1);
                    x.escalate(11, manual(Scope::Strategy, s), 1);
                    ASSERT_EQ(x.effective(Venue::BinanceUm, 1, 11), std::max({g, v, a, s}));
                }
}

TEST(Circuits, OnlyGetsStricterUntilAHumanResumesThatScope) {
    Circuits x;
    x.escalate(11, manual(Scope::Strategy, Halted), 1);
    x.escalate(11, manual(Scope::Strategy, ReduceOnly), 2);
    x.escalate(11, manual(Scope::Strategy, Active), 3);
    EXPECT_EQ(x.level(Scope::Strategy, 11), Halted);

    x.escalate(1, manual(Scope::Account, ReduceOnly), 4);
    x.resume(Scope::Strategy, 11, 5); // 只恢复策略，账户那一级还在
    EXPECT_EQ(x.level(Scope::Strategy, 11), Active);
    EXPECT_EQ(x.effective(Venue::BinanceUm, 1, 11), ReduceOnly);
    x.resume(Scope::All, 0, 6);
    EXPECT_EQ(x.effective(Venue::BinanceUm, 1, 11), ReduceOnly); // 恢复「全局」不等于恢复全部
    x.resume(Scope::Account, 1, 7);
    EXPECT_EQ(x.effective(Venue::BinanceUm, 1, 11), Active);
}

TEST(Circuits, VenueOutageComesAndGoesWithoutTouchingOtherReasons) {
    Circuits x;
    x.escalate(kBn, {Scope::Venue, ReduceOnly, Reason::OrderNotFound, 0, 0, 1}, 1);
    x.escalate(11, {Scope::Strategy, Halted, Reason::Drawdown, 2, 1, 0}, 1);
    x.take_events();
    x.on_md_status(venue_status(MdStatus::State::Unavailable, 2));
    EXPECT_EQ(x.effective(Venue::BinanceUm, 9, 99), Unavailable);
    EXPECT_EQ(x.effective(Venue::Hyperliquid, 9, 99), Active);
    x.resume(Scope::Venue, kBn, 3); // 人工恢复不了「不可用」，但同一级的熔断解除了
    EXPECT_EQ(x.level(Scope::Venue, kBn), Unavailable);
    x.on_md_status(venue_status(MdStatus::State::Ok, 4));
    EXPECT_EQ(x.level(Scope::Venue, kBn), Active);
    EXPECT_EQ(x.effective(Venue::BinanceUm, 9, 11), Halted); // 策略自己的回撤还在

    auto e = x.take_events();
    ASSERT_EQ(e.size(), 3u);
    EXPECT_EQ(e[0].from, ReduceOnly);
    EXPECT_EQ(e[0].to, Unavailable);
    EXPECT_EQ(e[0].cause.reason, Reason::VenueUnavailable);
    EXPECT_EQ(e[0].ts_ns, 2);
    EXPECT_EQ(e[2].from, Unavailable);
    EXPECT_EQ(e[2].to, Active);
}

TEST(Circuits, OutageOfOneInstrumentOrMereStalenessIsNotAVenueOutage) {
    Circuits x;
    x.on_md_status(venue_status(MdStatus::State::Unavailable, 1, 7));
    x.on_md_status(venue_status(MdStatus::State::Stale, 1));
    EXPECT_EQ(x.effective(Venue::BinanceUm, 1, 11), Active);
    EXPECT_TRUE(x.take_events().empty());
}

TEST(Circuits, EventsFireOncePerReasonAndAgainAfterResume) {
    Circuits x;
    Trigger loss{Scope::Strategy, ReduceOnly, Reason::DayLoss, 3'210'000, 3'000'000, 0};
    for (int i = 0; i < 5; ++i)
        x.escalate(3, loss, i); // 每次定时都会报一遍
    x.escalate(3, {.scope = Scope::Strategy, .state = ReduceOnly, .reason = Reason::StrategyTrap},
               5); // 状态没变，但是新的原因
    auto e = x.take_events();
    ASSERT_EQ(e.size(), 2u);
    EXPECT_EQ(e[0].from, Active);
    EXPECT_EQ(e[0].to, ReduceOnly);
    EXPECT_EQ(describe(e[0]), "strategy:3 active → reduce_only，day_loss 3.21%（阈值 3.00%）");
    EXPECT_EQ(describe(e[1]), "strategy:3 reduce_only → reduce_only，strategy_trap");

    x.resume(Scope::Strategy, 3, 6);
    x.escalate(3, loss, 7); // 原因还成立：马上再降，再告警一次
    e = x.take_events();
    ASSERT_EQ(e.size(), 2u);
    EXPECT_EQ(e[0].to, Active);
    EXPECT_EQ(e[1].to, ReduceOnly);
}

TEST(Circuits, DescribeCarriesUnits) {
    auto text = [](std::uint32_t id, Trigger t) {
        return describe({.ts_ns = 0, .scope_id = id, .from = Active, .to = t.state, .cause = t});
    };
    EXPECT_EQ(text(kBn, {Scope::Venue, ReduceOnly, Reason::UnknownOrder, 31'000'000'000,
                         30'000'000'000, 1}),
              "venue:binance_um active → reduce_only，unknown_order 品种 1 31 秒（阈值 30 秒）");
    EXPECT_EQ(text(5, {Scope::Account, Halted, Reason::ReconcileDiff, -20, 0, 2}),
              "account:5 active → halted，reconcile_diff 品种 2 交易所比本地多 -20（数量 raw）");
    EXPECT_EQ(text(5, {Scope::Account, ReduceOnly, Reason::WalletFunds, 501 * kMoneyOne,
                       500 * kMoneyOne, 0}),
              "account:5 active → reduce_only，wallet_funds 501.00000000（阈值 500.00000000）");
    EXPECT_EQ(text(0, {Scope::All, Halted, Reason::VenueRejects, 10, 10, 0}),
              "all active → halted，venue_rejects 10 次（阈值 10 次）");
}

TEST(Circuits, AdminCommandsMapToStates) {
    using K = AdminCmd::Kind;
    Circuits x;
    auto send = [&](K kind) {
        x.on_admin({.ts = 1, .kind = kind, .scope = Scope::Account, .scope_id = 1});
        return x.level(Scope::Account, 1);
    };
    EXPECT_EQ(send(K::ReduceOnly), ReduceOnly);
    EXPECT_EQ(send(K::Halt), Halted);
    EXPECT_EQ(send(K::Flatten), Flatten);
    EXPECT_EQ(send(K::DisableStrategy), Flatten); // 启停策略不归这里
    EXPECT_EQ(send(K::Resume), Active);
}

// 进程重启后，把存下来的 cause 逐条补回去，就回到原来的状态。
TEST(Circuits, LevelsCanBeSavedAndReplayedAfterARestart) {
    Circuits before;
    before.escalate(0, manual(Scope::All, ReduceOnly), 1);
    before.escalate(3, {Scope::Strategy, Halted, Reason::Drawdown, 11, 10, 0}, 1);
    before.escalate(4, manual(Scope::Strategy, Halted), 1);
    before.resume(Scope::Strategy, 4, 2);
    Circuits after;
    for (const auto& l : before.levels())
        after.escalate(l.id, l.cause, 3);
    for (std::uint32_t s : {3u, 4u, 5u})
        EXPECT_EQ(after.effective(Venue::BinanceUm, 1, s),
                  before.effective(Venue::BinanceUm, 1, s));
    EXPECT_EQ(after.effective(Venue::BinanceUm, 1, 3), Halted);
}

TEST(Circuits, UnavailableCannotBeLatched) {
    Circuits x;
    EXPECT_THROW(x.escalate(0, manual(Scope::All, Unavailable), 1), std::invalid_argument);
}

// 随机操作：没有人工恢复，熔断这一半就只会变严；自动状态的进出从不影响它。
TEST(Circuits, RandomOperationsNeverLoosenALatchWithoutResume) {
    std::mt19937_64 rng(7);
    Circuits x;
    CircuitState latched = Active; // 对照：自己另记一份
    for (int i = 0; i < 20'000; ++i) {
        switch (rng() % 8) {
        case 0:
            x.resume(Scope::Venue, kBn, i);
            latched = Active;
            break;
        case 1:
        case 2:
            x.on_md_status(venue_status(static_cast<MdStatus::State>(rng() % 3), i));
            break;
        case 3:
            x.resume(Scope::Account, 1, i); // 别的级
            break;
        default: {
            auto s = static_cast<CircuitState>(rng() % 4);
            x.escalate(kBn, {Scope::Venue, s, static_cast<Reason>(rng() % 12), 0, 0, 0}, i);
            latched = strictest(latched, s);
        }
        }
        const auto& levels = x.levels();
        for (const auto& l : levels)
            if (l.scope == Scope::Venue)
                ASSERT_EQ(l.latched, latched);
    }
}

TEST(OrderWindow, CountsOnlyWhatIsStillInside) {
    OrderWindow w(10);
    w.add(0);
    w.add(5);
    EXPECT_EQ(w.count(9), 2);
    EXPECT_EQ(w.count(10), 1);        // 刚好满 10：滑出去
    EXPECT_EQ(w.next_expiry(10), 15); // 剩下的那个是 5 发的
    EXPECT_EQ(w.count(15), 0);
    EXPECT_EQ(w.next_expiry(15), 25); // 空的：等满一个窗口
}

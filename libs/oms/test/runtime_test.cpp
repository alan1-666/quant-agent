#include "quant/oms/runtime.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace quant::core;
using namespace quant::oms;
using quant::risk::CircuitEvent;
using quant::risk::CircuitState;
using quant::risk::Reason;
using quant::risk::Scope;
using CmdKind = GatewayCmd::Kind;

namespace {

constexpr Money kUsd = kMoneyOne;
constexpr std::int64_t kMs = 1'000'000, kSec = 1'000 * kMs, kMin = 60 * kSec;
constexpr std::int64_t kT0 = 1'800'000'000 * kSec; // 2027-01-15 08:00 UTC

Instrument perp(std::uint32_t id, const std::string& venue = "binance_um") {
    Instrument i;
    i.id = id;
    i.venue = venue;
    i.symbol = "X" + std::to_string(id);
    i.price_exp = 1;
    i.qty_exp = 3;
    i.tick = i.lot = 1;
    i.min_notional = 100 * kUsd;
    return i;
}

AccountConfig account(std::uint32_t strategy, std::uint32_t account_id,
                      std::vector<Instrument> instruments = {perp(1)}) {
    AccountConfig a;
    a.oms.start_sec = 1'800'000'000;
    a.oms.strategy_id = strategy;
    a.oms.account_id = account_id;
    a.oms.venue = venue_from(instruments[0].venue);
    a.oms.capital = 10'000 * kUsd;
    a.oms.rebalance_threshold = 50 * kUsd;
    for (const auto& i : instruments)
        a.oms.limits.instruments[i.id] = {.max_order_notional = 50'000 * kUsd,
                                          .max_order_qty = 1'000'000,
                                          .max_position_notional = 50'000 * kUsd};
    a.oms.limits.price_band = 5'000'000;
    a.oms.limits.strategy_max_gross = a.oms.limits.account_max_gross = 50'000 * kUsd;
    a.oms.limits.max_leverage_bp = 30'000;
    a.oms.limits.strategy_orders_per_window = a.oms.limits.venue_orders_per_window = 100;
    a.oms.limits.stale_after_ns = 10 * kMin;
    a.oms.limits.max_consecutive_rejects = 5;
    a.instruments = std::move(instruments);
    return a;
}

// 一个账户、手工喂消息。价格 50000.0，0.001 个 = 50 美元，权益 1 万。
struct Rig {
    Desk desk;
    std::vector<GatewayCmd> out;
    std::int64_t now = kT0;
    std::int64_t asked_ = 0;

    explicit Rig(AccountConfig a = account(7, 3)) : desk({std::move(a)}) {}

    AccountRuntime& rt() { return *desk.accounts()[0]; }
    std::int64_t position(std::uint32_t id = 1) { return rt().oms().position(id); }
    CircuitState state() { return rt().oms().state(); }
    // 最近一次要快照的编号
    std::int64_t asked() {
        for (const auto& c : out)
            if (c.kind == CmdKind::Snapshot)
                asked_ = static_cast<std::int64_t>(c.order.cl_id);
        return asked_;
    }
    std::vector<GatewayCmd> take(std::optional<CmdKind> only = {}) {
        asked();
        auto all = std::exchange(out, {});
        if (only)
            std::erase_if(all, [&](const GatewayCmd& c) { return c.kind != *only; });
        return all;
    }
    std::size_t count(CmdKind kind) { return take(kind).size(); }
    OrderRequest new_order() {
        auto n = take(CmdKind::New);
        EXPECT_EQ(n.size(), 1u);
        return n.empty() ? OrderRequest{} : n[0].order;
    }
    void tick(std::int64_t after = 0) {
        now += after;
        desk.on(Tick{now}, out);
    }
    void market(std::int64_t mark = 500'000, std::uint32_t id = 1) {
        desk.on(Bbo{.recv_ts = now, .instrument_id = id, .bid = mark - 1, .ask = mark + 1}, out);
        desk.on(Funding{.recv_ts = now, .instrument_id = id, .mark = mark}, out);
    }
    // 回答最近一次请求；给了 request 就是回答那一次。
    void snapshot(std::vector<std::pair<std::uint32_t, std::int64_t>> positions,
                  Money equity = 10'000 * kUsd, std::int64_t liq = 0, Money maint = 0,
                  std::int64_t request = 0) {
        const std::int64_t snapshot_id = request ? request : asked();
        desk.on(AccountState{.recv_ts = now,
                             .snapshot_id = snapshot_id,
                             .account_id = 3,
                             .n_positions = static_cast<std::uint32_t>(positions.size()),
                             .equity = equity,
                             .maint_margin = maint},
                out);
        for (auto [id, qty] : positions)
            desk.on(PositionState{.recv_ts = now,
                                  .snapshot_id = snapshot_id,
                                  .account_id = 3,
                                  .instrument_id = id,
                                  .position = qty,
                                  .liq_price = liq},
                    out);
    }
    // 过 30 秒，定时要一次快照并马上回答。
    void sync(std::vector<std::pair<std::uint32_t, std::int64_t>> positions,
              Money equity = 10'000 * kUsd, std::int64_t liq = 0, Money maint = 0) {
        tick(30 * kSec);
        now += 100 * kMs;
        snapshot(std::move(positions), equity, liq, maint);
    }
    void venue(MdStatus::State s, std::uint32_t instrument = 0) {
        desk.on(
            MdStatus{
                .recv_ts = now, .venue = Venue::BinanceUm, .instrument_id = instrument, .state = s},
            out);
    }
    void target(double weight, std::int64_t bar_close = 0) {
        desk.on(TargetWeight{.bar_close_ns = bar_close ? bar_close : now,
                             .strategy_id = 7,
                             .instrument_id = 1,
                             .index = 0,
                             .n = 1,
                             .weight = weight},
                out);
    }
    void report(const OrderRequest& o, OrderStatus status, std::int64_t fill = 0,
                RejectReason reason = RejectReason::None, Money fee = 0) {
        Exec e{.recv_ts = now, .account_id = 3, .report = {}};
        e.report.cl_id = o.cl_id;
        e.report.instrument_id = o.instrument_id;
        e.report.status = status;
        e.report.reason = reason;
        e.report.side = o.side;
        e.report.fill_price = o.price;
        e.report.fill_qty = fill;
        e.report.fee = fee;
        desk.on(e, out);
    }
    void admin(AdminCmd::Kind kind, Scope scope, std::uint32_t id) {
        desk.on(AdminCmd{.ts = now, .kind = kind, .scope = scope, .scope_id = id}, out);
    }
    // 走完重启恢复，持仓是 positions，已经有行情。
    void boot(std::vector<std::pair<std::uint32_t, std::int64_t>> positions = {},
              Money equity = 10'000 * kUsd) {
        desk.start(now, out);
        market();
        tick(2 * kSec);
        snapshot(std::move(positions), equity);
        EXPECT_EQ(rt().phase(), Phase::WaitingTarget);
        take();
        desk.circuits().take_events();
    }
    std::vector<Reason> reasons() {
        std::vector<Reason> r;
        for (const auto& e : desk.circuits().take_events())
            r.push_back(e.cause.reason);
        return r;
    }
};

} // namespace

// ---- 重启恢复 ----

TEST(Recovery, CancelsThenAdoptsTheSnapshotThenWaitsForATarget) {
    Rig r;
    r.desk.start(r.now, r.out);
    auto c = r.take();
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0].kind, CmdKind::CancelAll);
    EXPECT_EQ(c[0].account_id, 3u);
    EXPECT_EQ(r.state(), CircuitState::Halted);
    r.market();

    r.tick(2 * kSec - 1); // 安静还不够久
    EXPECT_TRUE(r.take().empty());
    r.tick(1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);

    r.target(0.5); // 恢复期间收到的目标先放着
    r.tick(100 * kMs);
    EXPECT_TRUE(r.take().empty());
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);

    r.snapshot({{1, 40}}, 9'000 * kUsd);
    // 快照一到就建好持仓，放着的目标还没过期，接着执行：目标 100，已有 40
    EXPECT_EQ(r.position(), 40);
    EXPECT_EQ(r.rt().equity(), 9'000 * kUsd);
    EXPECT_EQ(r.rt().phase(), Phase::Active);
    EXPECT_EQ(r.new_order().qty, 60);

    std::vector<std::pair<CircuitState, CircuitState>> path;
    for (const auto& e : r.desk.circuits().take_events()) {
        EXPECT_EQ(e.cause.reason, Reason::Recovering);
        path.emplace_back(e.from, e.to);
    }
    using enum CircuitState;
    EXPECT_EQ(path, (std::vector<std::pair<CircuitState, CircuitState>>{
                        {Active, Halted}, {Halted, ReduceOnly}, {ReduceOnly, Active}}));
}

TEST(Recovery, StaysReduceOnlyUntilTheFirstTarget) {
    Rig r;
    r.boot({{1, 40}});
    r.tick(kMin);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly);
    EXPECT_EQ(r.count(CmdKind::New), 0u); // 没有目标：持仓放着不动
    r.target(0.0);
    EXPECT_EQ(r.state(), CircuitState::Active);
    EXPECT_EQ(r.new_order().side, Side::Sell);
}

TEST(Recovery, EveryStepIsRetriedAndCounted) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.take();
    for (std::uint64_t i = 1; i <= 3; ++i) { // 快照一直不来：10 秒后从撤单重来
        r.tick(10 * kSec - 1);
        EXPECT_TRUE(r.take().empty());
        r.tick(1);
        EXPECT_EQ(r.count(CmdKind::CancelAll), 1u);
        EXPECT_EQ(r.rt().counters().recovery_retries, i);
        r.tick(2 * kSec);
        EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    }
    r.snapshot({{1, 5}});
    EXPECT_EQ(r.position(), 5);
}

TEST(Recovery, ReportsFromTheOldProcessRestartTheCancelStep) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.take();
    OrderRequest old{
        .cl_id = 5, .instrument_id = 1, .side = Side::Buy, .kind = {}, .price = 1, .qty = 9};
    r.now += kSec;
    r.report(old, OrderStatus::Canceled); // 撤单确认：安静时间从这里重新算
    r.tick(2 * kSec - 1);
    EXPECT_TRUE(r.take().empty());
    r.tick(1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);

    r.now += kMs;
    r.report(old, OrderStatus::Filled, 9); // 拉快照期间又成交：快照可能是成交之前的
    EXPECT_EQ(r.count(CmdKind::CancelAll), 1u);
    r.snapshot({}); // 旧快照到了，不认
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
    r.tick(2 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.snapshot({{1, 9}});
    EXPECT_EQ(r.position(), 9);
}

TEST(Recovery, EndlessReportsDoNotStallTheCancelStepSilently) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.take();
    OrderRequest old{.cl_id = 5, .instrument_id = 1, .side = {}, .kind = {}, .price = 1, .qty = 9};
    for (int i = 0; i < 10; ++i) {
        r.now += kSec;
        r.report(old, OrderStatus::PartiallyFilled, 1);
    }
    EXPECT_EQ(r.count(CmdKind::CancelAll), 1u); // 10 秒还没安静下来，再撤一次
    EXPECT_EQ(r.rt().counters().recovery_retries, 1u);
}

// 撤单没发出去时同样是安静的，不能当成撤完了。
TEST(Recovery, AnOutageAtStartPostponesTheCancelInsteadOfAssumingIt) {
    Rig r;
    r.venue(MdStatus::State::Unavailable);
    r.desk.start(r.now, r.out);
    for (int i = 0; i < 60; ++i)
        r.tick(kSec);
    EXPECT_TRUE(r.take().empty());
    EXPECT_EQ(r.rt().counters().recovery_retries, 0u); // 还没开始，不算重来

    r.venue(MdStatus::State::Ok);
    EXPECT_EQ(r.count(CmdKind::CancelAll), 1u);
    r.tick(2 * kSec - 1); // 安静时间从真正发出撤单算起
    EXPECT_TRUE(r.take().empty());
    r.tick(1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.snapshot({{1, 40}});
    EXPECT_EQ(r.rt().phase(), Phase::WaitingTarget);
}

TEST(Recovery, AnOutageHalfwayStartsOverFromTheCancel) {
    // 断在等安静的时候、安静刚好够久的那一刻、等快照的时候
    for (std::int64_t quiet : {kSec, 2 * kSec, 3 * kSec}) {
        SCOPED_TRACE(quiet);
        Rig r;
        r.desk.start(r.now, r.out);
        if (quiet > 2 * kSec)
            r.tick(2 * kSec);
        r.now = kT0 + quiet;
        r.take();
        r.venue(MdStatus::State::Unavailable);
        EXPECT_TRUE(r.take().empty());
        EXPECT_EQ(r.rt().counters().recovery_retries, 1u);
        r.snapshot({{1, 40}}); // 断线前要的，这时才到：不用
        r.tick(20 * kSec);
        EXPECT_TRUE(r.take().empty());
        EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
        r.venue(MdStatus::State::Ok);
        EXPECT_EQ(r.count(CmdKind::CancelAll), 1u);
        r.tick(2 * kSec);
        r.snapshot({{1, 40}});
        EXPECT_EQ(r.position(), 40);
        EXPECT_EQ(r.rt().counters().recovery_retries, 1u);
    }
}

// 超时重来之后，上一次请求的回答才到。
TEST(Recovery, OnlyTheAnswerToTheCurrentRequestIsAdopted) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.market();
    r.tick(2 * kSec);
    const std::int64_t first = r.asked();
    r.tick(10 * kSec); // 超时，从撤单重来
    r.now += 100 * kMs;
    OrderRequest old{
        .cl_id = 5, .instrument_id = 1, .side = Side::Buy, .kind = {}, .price = 1, .qty = 50};
    r.report(old, OrderStatus::Filled, 50); // 交易所的持仓变成 50
    r.tick(2 * kSec);
    ASSERT_NE(r.asked(), first);
    r.snapshot({}, 10'000 * kUsd, 0, 0, first);
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
    EXPECT_EQ(r.rt().counters().late_snapshots, 1u);
    r.take();
    r.snapshot({{1, 50}});
    EXPECT_EQ(r.position(), 50);
    r.target(0.5);
    EXPECT_EQ(r.new_order().qty, 50); // 目标 100，已有 50
}

TEST(Recovery, StartingOverIgnoresASnapshotAskedForBefore) {
    Rig r;
    r.boot({{1, 40}});
    r.tick(30 * kSec);
    const std::int64_t before = r.asked();
    r.desk.start(r.now, r.out); // 同一时刻重来：编号也不能一样
    r.snapshot({{1, 40}});
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
    r.tick(2 * kSec);
    r.snapshot({{1, 40}}, 10'000 * kUsd, 0, 0, before);
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
    r.snapshot({{1, 43}});
    EXPECT_EQ(r.position(), 43);
}

TEST(Recovery, IncompleteOrAmbiguousSnapshotsAreNotAdopted) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.desk.on(
        AccountState{.recv_ts = r.now, .snapshot_id = r.asked(), .account_id = 3, .n_positions = 2},
        r.out);
    r.desk.on(PositionState{.recv_ts = r.now,
                            .snapshot_id = r.asked(),
                            .account_id = 3,
                            .instrument_id = 1,
                            .position = 1},
              r.out);
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling); // 还差一条
    r.snapshot({{1, 10}, {1, -4}});                // 双向持仓：同一个品种两条
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
    EXPECT_EQ(r.rt().counters().bad_snapshots, 2u);
    r.snapshot({{1, 6}});
    EXPECT_EQ(r.position(), 6);
}

TEST(Recovery, ATargetHeldTooLongIsDropped) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.market();
    r.target(0.5);
    r.tick(2 * kSec);
    r.now += kMin;
    r.snapshot({});
    EXPECT_EQ(r.rt().phase(), Phase::WaitingTarget);
    EXPECT_EQ(r.rt().counters().late_targets, 1u);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
}

// ---- 目标 ----

TEST(Targets, AGroupTakesEffectOnlyWhenComplete) {
    auto cfg = account(7, 3, {perp(1), perp(2), perp(4)});
    Rig r(cfg);
    r.market(500'000, 1);
    r.market(500'000, 2);
    r.market(500'000, 4);
    r.boot();
    auto send = [&](std::uint32_t id, std::uint32_t index, std::uint32_t n, double w = 0.2,
                    std::int64_t bar = 0) {
        r.desk.on(TargetWeight{.bar_close_ns = bar ? bar : r.now,
                               .strategy_id = 7,
                               .instrument_id = id,
                               .index = index,
                               .n = n,
                               .weight = w},
                  r.out);
    };
    send(1, 0, 3);
    send(2, 1, 3);
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    send(4, 2, 3, 0.2, r.now - kSec);
    EXPECT_EQ(r.count(CmdKind::New), 3u);
    EXPECT_EQ(r.rt().counters().bad_targets, 0u);

    r.now += kMin;
    std::uint64_t bad = 0;
    auto broken = [&] {
        EXPECT_EQ(r.count(CmdKind::Cancel) + r.count(CmdKind::New), 0u);
        EXPECT_EQ(r.rt().counters().bad_targets, ++bad); // 每组只计一次
        r.now += kSec;
    };
    send(1, 0, 3), send(4, 2, 3), broken();       // 中间缺一条
    send(2, 1, 3), send(4, 2, 3), broken();       // 缺开头
    send(1, 0, 2), send(1, 1, 2), broken();       // 同一个品种两次
    send(1, 0, 2), send(9, 1, 2), broken();       // 不认识的品种
    send(1, 0, 2, 1.01), send(2, 1, 2), broken(); // 超出 [-1, 1]
    send(1, 0, 2, std::numeric_limits<double>::quiet_NaN()), broken();
    send(1, 0, 9), broken(); // 比品种还多
    send(1, 0, 2);
    r.now += kSec;
    send(1, 0, 1); // 上一组没收齐，新的一组来了：旧的作废，新的生效
    EXPECT_EQ(r.rt().counters().bad_targets, ++bad);
    r.desk.on(TargetWeight{.bar_close_ns = r.now, .strategy_id = 8, .instrument_id = 1, .n = 1},
              r.out);
    EXPECT_EQ(r.rt().counters().bad_targets, bad); // 别的策略的，不归我们管
}

TEST(Targets, LateOnesAreDroppedAndCounted) {
    Rig r;
    r.boot();
    r.target(0.5, r.now - kMin - 1);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    EXPECT_EQ(r.rt().counters().late_targets, 1u);
    r.target(0.5, r.now - kMin); // 刚好一根的周期：还算数
    EXPECT_EQ(r.count(CmdKind::New), 1u);
    r.target(0.9, r.now - kMin - 1);
    r.target(0.9, r.now - 2 * kMin); // 比已经执行的还旧
    EXPECT_EQ(r.rt().counters().late_targets, 3u);
}

// 目标只在给出来的那一刻换算成数量。价格变了不跟着重算，否则每一笔行情都会引出小单。
TEST(Targets, AreAppliedOnceNotOnEveryPriceMove) {
    Rig r;
    r.boot();
    r.target(0.5);
    const auto o = r.new_order();
    r.report(o, OrderStatus::Filled, o.qty);
    r.market(600'000);
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
}

TEST(Targets, OlderThanTheOneAlreadyExecutedAreDropped) {
    Rig r;
    r.boot();
    r.target(0.5);
    r.take();
    r.target(-0.5, r.now - kSec); // 没过一根 K 线，但比已经执行的旧
    r.tick(kSec);
    EXPECT_TRUE(r.take().empty());
    EXPECT_EQ(r.rt().counters().late_targets, 1u);
}

// 只在变化时才输出的策略：离场那一句晚到了，它不会再说第二遍。
TEST(Targets, AMissedChangeIsAppliedOnceTheStrategyHasCaughtUp) {
    Rig r;
    r.boot({{1, 100}});
    r.target(0.5);
    EXPECT_EQ(r.count(CmdKind::New), 0u); // 已经到位
    r.now += 5 * kMin;
    r.market();
    r.target(0.9, r.now - 4 * kMin);
    r.target(0.0, r.now - 3 * kMin);
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 0u); // 太晚的不按它下单：后面可能还有话没说完
    EXPECT_EQ(r.rt().counters().late_targets, 2u);
    r.desk.on(StrategyStatus{.ts = r.now, .strategy_id = 7, .state = StrategyStatus::State::Loaded},
              r.out);
    const auto o = r.new_order();
    EXPECT_EQ(o.side, Side::Sell);
    EXPECT_EQ(o.qty, 100);
}

TEST(Targets, AMissedChangeRidesAlongWithTheNextGroup) {
    Rig r(account(7, 3, {perp(1), perp(2)}));
    r.market(500'000, 2);
    r.boot({{1, 40}, {2, 40}});
    auto send = [&](std::uint32_t id, double w, std::int64_t bar) {
        r.desk.on(
            TargetWeight{
                .bar_close_ns = bar, .strategy_id = 7, .instrument_id = id, .n = 1, .weight = w},
            r.out);
    };
    send(2, 0.0, r.now - 2 * kMin);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    send(1, 0.2, r.now); // 只说了品种 1，它已经到位
    EXPECT_EQ(r.new_order().instrument_id, 2u);

    // 出错之后重新加载的是新实例，不记得以前说过什么
    r.now += kMin;
    send(1, 0.0, r.now - 2 * kMin + 1);
    for (auto state : {StrategyStatus::State::Trapped, StrategyStatus::State::Loaded})
        r.desk.on(StrategyStatus{.ts = r.now, .strategy_id = 7, .state = state}, r.out);
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
}

// 还没有行情，先来的一组等着。后来的一组只提了另一个品种，不能把前面那组冲掉。
TEST(Targets, AWaitingGroupIsNotLostWhenAnotherArrives) {
    Rig r(account(7, 3, {perp(1), perp(2)}));
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.snapshot({});
    r.take();
    for (std::uint32_t id : {1u, 2u})
        r.desk.on(TargetWeight{.bar_close_ns = r.now + id,
                               .strategy_id = 7,
                               .instrument_id = id,
                               .n = 1,
                               .weight = 0.2},
                  r.out);
    r.market(500'000, 1);
    r.market(500'000, 2);
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 2u);
}

TEST(Targets, WaitForMarketDataInsteadOfVanishing) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.snapshot({});
    r.target(0.5); // 还没有任何行情
    r.desk.on(Bbo{.recv_ts = r.now, .instrument_id = 1, .bid = 499'999, .ask = 500'001}, r.out);
    r.tick(kSec); // 只有盘口、没有标记价格也不行：风控会拒，还会算成连续拒单
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    EXPECT_EQ(r.rt().oms().counters().risk_rejects, 0u);
    r.market();
    r.tick(kSec);
    EXPECT_EQ(r.count(CmdKind::New), 1u);
}

TEST(Targets, SpotRefusesNegativeWeights) {
    Instrument weth = perp(1, "uniswap_v3_arb");
    weth.kind = Kind::Spot;
    weth.pool = {.base_decimals = 18, .quote_decimals = 6, .gas_units = 1, .max_impact = 100'000};
    Rig r(account(7, 3, {weth}));
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.snapshot({});
    r.take();
    r.desk.on(Bbo{.recv_ts = r.now, .instrument_id = 1, .bid = 499'999, .ask = 500'001}, r.out);
    r.target(-0.1);
    EXPECT_EQ(r.rt().counters().bad_targets, 1u);
    r.now += kSec;
    r.target(0.5); // 池子没有标记价格，用盘口中间价
    auto o = r.new_order();
    EXPECT_EQ(o.kind, OrderKind::Ioc);
    EXPECT_EQ(o.qty, 99); // 5000 ÷ 50000.1，往下取整
}

// ---- 对账 ----

TEST(Reconcile, APersistentDifferenceHaltsTheAccountAndChangesNothing) {
    Rig r;
    r.boot({{1, 40}});
    r.target(0.2); // 正好 40：不用动
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    r.tick(30 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.now += 100 * kMs;
    r.snapshot({{1, 43}});
    EXPECT_EQ(r.state(), CircuitState::Active); // 第一次：先怀疑
    r.tick(5 * kSec - 1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 0u);
    r.tick(1); // 不等 30 秒，5 秒后就再看一次
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.now += 100 * kMs;
    r.snapshot({{1, 43}});
    EXPECT_EQ(r.state(), CircuitState::Halted);
    auto e = r.desk.circuits().take_events();
    ASSERT_FALSE(e.empty());
    EXPECT_EQ(e.back().cause.reason, Reason::ReconcileDiff);
    EXPECT_EQ(e.back().cause.scope, Scope::Account);
    EXPECT_EQ(e.back().cause.value, 3);
    EXPECT_EQ(e.back().cause.instrument_id, 1u);
    EXPECT_EQ(r.position(), 40); // 不自动改

    // 差异还在时人工恢复，马上再降；差异消失后恢复才有用
    r.admin(AdminCmd::Kind::Resume, Scope::Account, 3);
    EXPECT_EQ(r.state(), CircuitState::Halted);
    r.tick(30 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 40}});
    EXPECT_EQ(r.state(), CircuitState::Halted);
    r.admin(AdminCmd::Kind::Resume, Scope::Account, 3);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Reconcile, StartingOverAcceptsTheVenueAsTruth) {
    Rig r;
    r.boot({{1, 40}});
    for (int i = 0; i < 2; ++i) {
        r.tick(30 * kSec);
        r.now += 100 * kMs;
        r.snapshot({{1, 43}});
    }
    EXPECT_EQ(r.state(), CircuitState::Halted);
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.snapshot({{1, 43}});
    EXPECT_EQ(r.position(), 43);
    r.admin(AdminCmd::Kind::Resume, Scope::Account, 3);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly); // 等目标
}

TEST(Reconcile, ASnapshotThatLagsBehindOnceIsForgiven) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::Filled, 100);
    r.tick(30 * kSec);
    r.now += 100 * kMs;
    r.snapshot({}); // 交易所的快照还是成交前的
    r.tick(5 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 100}});
    r.tick(30 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 99}}); // 隔了一次正常的，重新数
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.tick(5 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 98}}); // 两次差的不一样多
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Reconcile, FillsStillOnTheirWayNeverCount) {
    auto cfg = account(7, 3);
    cfg.oms.requote_ns = cfg.oms.deadline_ns = 10 * kMin;
    Rig r(cfg);
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::New);
    // 交易所已经成交 60，快照里看得到，成交回报还没到：差额一直是 60，但单子还活着
    for (int i = 0; i < 4; ++i) {
        r.tick(30 * kSec);
        EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
        r.now += kMs;
        r.snapshot({{1, 60}});
    }
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 4u);
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.tick(30 * kSec);
    r.report(o, OrderStatus::PartiallyFilled, 60);
    r.report(o, OrderStatus::Filled, 40);
    // 快照是在成交之前要的，到得比成交晚：这一次也不能比
    r.snapshot({{1, 60}});
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 5u);
    r.take();
    r.tick(5 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 0u); // 没有起疑，不用提前再看
    r.tick(25 * kSec);
    r.now += 1;
    r.snapshot({{1, 100}});
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 0u);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

// 每笔成交 50，两次快照各慢一笔：差额都是 -50，但不是同一个差异。
TEST(Reconcile, EqualLagsWithAFillInBetweenAreNotAConfirmation) {
    Rig r;
    r.boot();
    r.target(0.25);
    r.report(r.new_order(), OrderStatus::Filled, 50);
    r.sync({}); // 慢一笔：先怀疑
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::New);
    r.tick(5 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 50}}); // 快照是对的，但有活着的单，没法比
    r.report(o, OrderStatus::Filled, 50);
    r.sync({{1, 50}}); // 又慢一笔
    EXPECT_EQ(r.state(), CircuitState::Active);
    // 一直停在「怀疑」也没有结论，要能从计数里看出来
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 3u);
    r.tick(5 * kSec);
    r.now += 100 * kMs;
    r.snapshot({{1, 50}}); // 这次中间没有动静，是真的
    EXPECT_EQ(r.state(), CircuitState::Halted);
}

TEST(Reconcile, ALateAnswerToAnEarlierRequestIsNotCompared) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::New);
    r.tick(30 * kSec);
    const std::int64_t first = r.asked();
    r.report(o, OrderStatus::Filled, 100);
    r.tick(10 * kSec); // 超时，再要一次
    ASSERT_NE(r.asked(), first);
    r.now += kMs;
    for (int i = 0; i < 2; ++i) // 成交之前取的。只看时间的话，它像是成交之后要的
        r.snapshot({}, 10'000 * kUsd, 0, 0, first);
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.snapshot({{1, 100}});
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 0u);
    EXPECT_EQ(r.rt().counters().late_snapshots, 2u);
}

// 持仓确认对不上之后再平仓：平的是交易所那边有的数量，不是本地记错的数量。
TEST(Reconcile, FlattenClosesWhatTheVenueHolds) {
    for (std::int64_t real : {30, 0, 160, -20}) {
        SCOPED_TRACE(real);
        Rig r;
        r.boot({{1, 100}});
        r.target(0.5);
        r.sync({{1, real}});
        r.sync({{1, real}});
        EXPECT_EQ(r.state(), CircuitState::Halted);
        r.take();
        r.admin(AdminCmd::Kind::Flatten, Scope::Account, 3);
        if (real == 0) {
            EXPECT_EQ(r.count(CmdKind::New), 0u);
            continue;
        }
        auto o = r.new_order();
        EXPECT_EQ(o.side, real > 0 ? Side::Sell : Side::Buy);
        EXPECT_EQ(o.qty, std::abs(real));
        r.report(o, OrderStatus::Filled, o.qty);
        EXPECT_EQ(r.rt().oms().venue_position(1), 0);
        EXPECT_EQ(r.position(), 100 - real); // 本地的数不改，只跟着成交走
        r.sync({{1, real}});                 // 快照慢半拍，还是平仓前的：不能再平一遍
        r.sync({});
        EXPECT_EQ(r.count(CmdKind::New), 0u);
        EXPECT_EQ(r.state(), CircuitState::Flatten);
    }
}

TEST(Reconcile, LiquidationDistanceFollowsTheVenuePosition) {
    Rig r;
    r.boot({{1, 100}});
    r.target(0.5);
    r.sync({{1, 30}}, 10'000 * kUsd, 470'000);
    r.sync({{1, 30}}, 10'000 * kUsd, 470'000);
    r.take();
    r.market(490'000); // 离强平价 4.08%
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Flatten);
    EXPECT_EQ(r.new_order().qty, 30);

    Rig hidden; // 本地以为是空仓，交易所还有
    hidden.boot();
    hidden.target(0.0);
    hidden.sync({{1, 30}}, 10'000 * kUsd, 470'000);
    hidden.sync({{1, 30}}, 10'000 * kUsd, 470'000);
    hidden.take();
    hidden.market(490'000);
    EXPECT_EQ(hidden.rt().equity(), 9'970 * kUsd); // 0.03 个跌了 1000 美元
    hidden.tick(kSec);
    EXPECT_EQ(hidden.new_order().qty, 30);
}

// 差异还没确认就平仓，会按本地的数量平过头。确认之后要自己补平回来。
TEST(Reconcile, OvershootBeforeConfirmationIsCorrected) {
    Rig r;
    r.boot({{1, 100}});
    r.target(0.5);
    r.sync({{1, 30}}); // 只看到一次
    r.take();
    r.admin(AdminCmd::Kind::Flatten, Scope::Account, 3);
    auto o = r.new_order();
    EXPECT_EQ(o.qty, 100);
    r.report(o, OrderStatus::Filled, 100);
    for (int i = 0; i < 2; ++i) {
        r.tick(5 * kSec);
        r.now += 100 * kMs;
        r.snapshot({{1, -70}});
    }
    o = r.new_order();
    EXPECT_EQ(o.side, Side::Buy);
    EXPECT_EQ(o.qty, 70);
}

TEST(Reconcile, APositionInAnInstrumentWeDoNotTradeCountsAtOnce) {
    Rig r;
    r.boot();
    r.sync({{9, 0}}); // 有这一条但数量是 0：没事
    EXPECT_NE(r.state(), CircuitState::Halted);
    r.sync({{9, -2}});
    EXPECT_EQ(r.state(), CircuitState::Halted);
    EXPECT_EQ(r.desk.circuits().take_events().back().cause.instrument_id, 9u);
}

TEST(Reconcile, AFillWeCannotPlaceTriggersAnImmediateSnapshot) {
    Rig r;
    r.boot();
    r.tick(kSec);
    r.take();
    OrderRequest stranger{
        .cl_id = 99, .instrument_id = 1, .side = {}, .kind = {}, .price = 1, .qty = 1};
    r.report(stranger, OrderStatus::Filled, 1);
    auto first = r.take(CmdKind::Snapshot);
    ASSERT_EQ(first.size(), 1u);
    // 又来一笔：等在途的那份回来再要。现在就要，在途的那份就作废了
    r.report(stranger, OrderStatus::Filled, 1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 0u);
    r.snapshot({});
    auto second = r.take(CmdKind::Snapshot);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_NE(first[0].order.cl_id, second[0].order.cl_id); // 还是同一时刻，编号也不同
    EXPECT_EQ(r.position(), 0);
}

// 单子被拒，也可能是仓位已经被别人动过了，不等定时的那次。只挂单的单因为会立刻成交而被拒，不是。
TEST(Reconcile, AVenueRejectTriggersAnImmediateSnapshot) {
    for (auto why : {RejectReason::WouldCross, RejectReason::None}) {
        Rig r;
        r.boot();
        r.target(0.5);
        r.report(r.new_order(), OrderStatus::Rejected, 0, why);
        EXPECT_EQ(r.count(CmdKind::Snapshot), why == RejectReason::None ? 1u : 0u);
    }
}

// 守护进程、强平、手工单的成交：马上要的那份快照就要用得上，5 秒后再看一次就停机。
TEST(Reconcile, AFillThatIsNotOursIsConfirmedInFiveSeconds) {
    Rig r;
    r.boot({{1, 100}});
    r.target(0.5); // 正好 100，不用动
    r.tick(kSec);
    r.take();
    OrderRequest stranger{
        .cl_id = 99, .instrument_id = 1, .side = Side::Sell, .kind = {}, .price = 1, .qty = 100};
    r.report(stranger, OrderStatus::Filled, 100);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.now += 100 * kMs;
    r.snapshot({});
    EXPECT_EQ(r.state(), CircuitState::Active); // 才看到一次
    r.tick(5 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.now += 100 * kMs;
    r.snapshot({});
    EXPECT_EQ(r.rt().oms().venue_diff(1), -100);
    EXPECT_EQ(r.state(), CircuitState::Halted);
    EXPECT_EQ(r.position(), 100);
}

// 自己的成交刚到，交易所的快照还慢半拍，这时重复的成交回报又催来几份快照：
// 隔得太近的两份是同一次慢，不能算确认。
TEST(Reconcile, SnapshotsTooCloseTogetherAreNotAConfirmation) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::Filled, 100);
    r.sync({}); // 慢半拍：先怀疑
    r.take();
    for (int i = 0; i < 3; ++i) {
        r.now += 100 * kMs;
        r.report(o, OrderStatus::Filled, 100); // 重复的
        EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
        r.snapshot({});
        EXPECT_EQ(r.state(), CircuitState::Active);
    }
    r.tick(5 * kSec - 300 * kMs - 1); // 从第一次怀疑算起
    EXPECT_EQ(r.count(CmdKind::Snapshot), 0u);
    r.tick(1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.snapshot({{1, 100}});
    EXPECT_EQ(r.state(), CircuitState::Active);
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 0u);
}

// 起疑之后马上又被催来一份，过了 5 秒多才回答：它还是在同一次慢半拍的时候要的，不能算确认。
TEST(Reconcile, ASecondLookAskedTooSoonIsNotAConfirmationHoweverLateItArrives) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::Filled, 100);
    r.sync({}); // 慢半拍：先怀疑
    r.take();
    r.now += 100 * kMs;
    r.report(o, OrderStatus::Filled, 100); // 重复的
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.now += 6 * kSec;
    r.snapshot({});
    EXPECT_EQ(r.state(), CircuitState::Active);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u); // 马上再要一份，这份才算
    r.snapshot({{1, 100}});
    EXPECT_EQ(r.state(), CircuitState::Active);
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 0u);
}

// 仓位被别人（守护进程、强平、人工）平掉，本地还在平仓、减仓，或者什么都没做。守护进程平的是整个账户，
// 所以常常很多品种一起来。下单和查快照各走一条连接，答完一个才轮到下一个，和真网关一样。
namespace {
struct ClosedElsewhere {
    enum class Way { Flatten, Disable, Reduce, Idle } way; // Reduce：没收到停机通知，策略自己在减仓
    std::uint32_t n;                                       // 几个品种
    int cap;                                               // 10 秒内最多几张单
    std::int64_t trip, snapshot_trip;                      // 一张单、一份快照要多久才有回答
    int fills;           // 每个品种推来几笔不是自己的成交，每 20 毫秒一笔，各品种轮着来
    std::int64_t within; // 最多这么久，全部品种都要确认
};

void expect_converges(const ClosedElsewhere& c) {
    using Way = ClosedElsewhere::Way;
    SCOPED_TRACE("way " + std::to_string(static_cast<int>(c.way)) + ", n " + std::to_string(c.n) +
                 ", cap " + std::to_string(c.cap) + ", trip " + std::to_string(c.trip / kMs) +
                 " ms, snapshot " + std::to_string(c.snapshot_trip / kMs) + " ms, fills " +
                 std::to_string(c.fills));
    std::vector<Instrument> instruments;
    std::vector<std::pair<std::uint32_t, std::int64_t>> held;
    for (std::uint32_t id = 1; id <= c.n; ++id) {
        instruments.push_back(perp(id));
        held.emplace_back(id, 100);
    }
    auto cfg = account(7, 3, instruments);
    cfg.oms.capital = c.n * 10'000 * kUsd;
    cfg.oms.limits.strategy_orders_per_window = cfg.oms.limits.venue_orders_per_window = c.cap;
    Rig r(cfg);
    auto market = [&] {
        for (const auto& i : instruments)
            r.market(500'000, i.id);
    };
    auto target = [&](double each) {
        for (std::uint32_t i = 0; i < c.n; ++i)
            r.desk.on(TargetWeight{.bar_close_ns = r.now,
                                   .strategy_id = 7,
                                   .instrument_id = i + 1,
                                   .index = i,
                                   .n = c.n,
                                   .weight = each / c.n},
                      r.out);
    };
    r.boot(held);
    market();
    target(0.5); // 正好是手里的，不用动
    r.tick(kSec);
    r.take();

    const std::int64_t start = r.now;
    if (c.way == Way::Flatten)
        r.admin(AdminCmd::Kind::Flatten, Scope::Account, 3);
    else if (c.way == Way::Disable)
        r.admin(AdminCmd::Kind::DisableStrategy, Scope::Strategy, 7);
    else if (c.way == Way::Reduce)
        target(0.2);
    // 交易所那边还剩多少。本地在下单的，已经平完了，成交的推送在后面慢慢到；没下单的，推一笔少一笔
    if (c.way != Way::Idle)
        held.clear();

    std::multimap<std::int64_t, GatewayCmd> answers;
    std::int64_t order_free = 0, snapshot_free = 0; // 两条连接各自什么时候空出来
    std::uint32_t orders = 0, fills = 0;
    std::int64_t confirmed = 0;
    // 全部确认之后再看 20 秒，不该再有单
    for (std::int64_t t = 0; t < (confirmed ? confirmed + 20 * kSec : 5 * kMin); t += 20 * kMs) {
        r.now = start + t;
        if (t % kSec == 0)
            market();
        if (fills < c.n * static_cast<std::uint32_t>(c.fills)) {
            const std::uint32_t i = fills++ % c.n;
            const std::int64_t qty = 100 / c.fills;
            if (!held.empty())
                held[i].second -= qty;
            r.report({.cl_id = 0,
                      .instrument_id = i + 1,
                      .side = Side::Sell,
                      .kind = {},
                      .price = 500'000,
                      .qty = 0},
                     OrderStatus::PartiallyFilled, qty);
        }
        while (!answers.empty() && answers.begin()->first <= r.now) {
            const GatewayCmd cmd = answers.extract(answers.begin()).mapped();
            if (cmd.kind == CmdKind::New)
                r.report(cmd.order, OrderStatus::Rejected);
            else
                r.snapshot(held, 10'000 * kUsd, 0, 0, static_cast<std::int64_t>(cmd.order.cl_id));
        }
        if (t % (100 * kMs) == 0)
            r.tick();
        for (const auto& cmd : r.take()) {
            if (cmd.kind == CmdKind::New) {
                ++orders;
                EXPECT_TRUE(cmd.order.reduce_only);
                EXPECT_FALSE(confirmed) << "确认之后还在下单";
                order_free = std::max(order_free, r.now) + c.trip;
                answers.emplace(order_free, cmd);
            } else if (cmd.kind == CmdKind::Snapshot) {
                snapshot_free = std::max(snapshot_free, r.now) + c.snapshot_trip;
                answers.emplace(snapshot_free, cmd);
            }
        }
        if (!confirmed && std::all_of(instruments.begin(), instruments.end(), [&](const auto& i) {
                return r.rt().oms().venue_diff(i.id) == -100;
            }))
            confirmed = t;
    }
    EXPECT_GT(confirmed, 0) << "一直没有全部确认";
    EXPECT_LE(confirmed, c.within);
    EXPECT_EQ(orders > 0, c.way != Way::Idle);
    EXPECT_LE(orders, 12 * c.n);
    EXPECT_GE(r.state(), CircuitState::Halted);
    for (const auto& i : instruments)
        EXPECT_FALSE(r.rt().oms().live_order_state(i.id));
    // 要来的每一份快照都用上了：整个账户的对账和权益从来没有停过
    EXPECT_EQ(r.rt().counters().late_snapshots, 0u);
    EXPECT_EQ(r.rt().counters().snapshot_timeouts, 0u);
}
} // namespace

// 只减仓的单张张被拒。不管几个品种、往返多慢、下单上限多大、有没有收到那些成交，
// 都要在有限张数、有限时间里确认差额并停机。
TEST(Reconcile, ClosingWhatSomeoneElseAlreadyClosedConverges) {
    using Way = ClosedElsewhere::Way;
    for (Way way : {Way::Flatten, Way::Disable, Way::Reduce})
        for (std::uint32_t n : {1u, 25u})
            for (int cap : {3, 50, 1000})
                for (std::int64_t trip : {20 * kMs, 250 * kMs, 2 * kSec})
                    for (std::int64_t snapshot_trip : {2 * trip, 9 * kSec})
                        for (int fills : {0, 5}) {
                            const bool usual = snapshot_trip <= 500 * kMs;
                            const std::int64_t within = !usual ? 110 : n == 1 ? 7 : 14;
                            expect_converges(
                                {way, n, cap, trip, snapshot_trip, fills, within * kSec});
                        }
}

// 本地什么都没做，成交一笔接一笔地推来：最后一笔之后，隔 5 秒看两次就停机。
TEST(Reconcile, FillsThatAreNotOursAreConfirmedRightAfterTheLastOne) {
    for (std::uint32_t n : {1u, 25u})
        for (std::int64_t snapshot_trip : {40 * kMs, 200 * kMs, 2 * kSec})
            for (int fills : {1, 5, 20}) {
                const std::int64_t last = (n * fills - 1) * 20 * kMs;
                expect_converges({ClosedElsewhere::Way::Idle, n, 50, 0, snapshot_trip, fills,
                                  last + 5 * kSec + 3 * snapshot_trip + 100 * kMs});
            }
}

TEST(Reconcile, AShortOutageIsFollowedByASnapshotAtOnce) {
    Rig r;
    r.boot();
    r.tick(30 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u); // 要了，还没答就断了
    r.venue(MdStatus::State::Unavailable);
    r.tick(15 * kSec);
    EXPECT_TRUE(r.take().empty());
    r.venue(MdStatus::State::Ok); // 断线期间可能漏了成交
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    EXPECT_EQ(r.rt().counters().snapshot_timeouts, 0u); // 断线丢的不算交易所没答
}

TEST(Reconcile, MissingSnapshotsAreAskedForAgain) {
    Rig r;
    r.boot();
    r.tick(30 * kSec);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    r.tick(10 * kSec - 1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 0u);
    r.tick(1);
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    EXPECT_EQ(r.rt().counters().snapshot_timeouts, 1u);
}

// ---- 实时风控接到账户上 ----

TEST(Live, EquityFollowsMarksAndFillsBetweenSnapshots) {
    Rig r;
    r.boot({{1, 100}}); // 多 0.1 个
    r.market(501'000);  // 涨 100 美元 → +10 美元
    EXPECT_EQ(r.rt().equity(), 10'010 * kUsd);
    r.target(0.0);
    auto o = r.new_order(); // 挂在卖一 50100.1
    r.report(o, OrderStatus::Filled, 100, RejectReason::None, 2 * kUsd);
    // 卖得比标记价高 0.1 美元 → 0.1 × 0.1 = +0.01，再减手续费 2
    EXPECT_EQ(r.rt().equity(), 10'008 * kUsd + kUsd / 100);
    r.market(600'000); // 空仓：价格怎么动都没关系
    EXPECT_EQ(r.rt().equity(), 10'008 * kUsd + kUsd / 100);
}

// 结算消息晚几分钟才到，里面的 mark 是结算那一刻的，不是现在的价格。
TEST(Live, ASettlementDoesNotMoveTheMarkBack) {
    Rig r;
    r.boot({{1, 200}});
    r.target(1.0);
    r.take();
    r.now += kMin;
    r.market(560'000);
    r.tick();
    const Money equity = r.rt().equity();
    EXPECT_EQ(equity, 11'200 * kUsd);
    r.now += kMin;
    r.desk.on(Funding{.recv_ts = r.now,
                      .instrument_id = 1,
                      .settled = 1,
                      .mark = 500'000,
                      .rate = 10'000,
                      .next_ns = r.now - 5 * kMin},
              r.out);
    r.tick(kSec);
    EXPECT_EQ(r.rt().equity(), equity);
    EXPECT_EQ(r.state(), CircuitState::Active);
    // 后加的账户补到的也得是标记价格
    r.desk.add(account(8, 4), r.now, r.out);
    r.tick(2 * kSec);
    EXPECT_EQ(r.desk.accounts()[1]->oms().state(), CircuitState::Halted); // 还在恢复
    const auto id = static_cast<std::int64_t>(r.take(CmdKind::Snapshot).back().order.cl_id);
    r.desk.on(AccountState{.recv_ts = r.now, .snapshot_id = id, .account_id = 4, .n_positions = 1},
              r.out);
    r.desk.on(PositionState{.recv_ts = r.now,
                            .snapshot_id = id,
                            .account_id = 4,
                            .instrument_id = 1,
                            .position = 100},
              r.out);
    EXPECT_NEAR(r.desk.accounts()[1]->oms().position_weight(1), 0.56, 1e-9);
}

TEST(Live, DayLossThenDrawdown) {
    Rig r;
    r.boot({{1, 200}}); // 1 万美元多头
    r.target(1.0);
    r.tick(kSec);
    r.market(485'000); // 跌 3%
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly);
    EXPECT_EQ(r.rt().marks().day_start, 10'000 * kUsd);
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly); // 还亏着：马上再降
    r.market(450'000);                              // 跌 10%
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Halted);
    auto why = r.reasons();
    EXPECT_NE(std::find(why.begin(), why.end(), Reason::Drawdown), why.end());

    r.market(500'000); // 涨回来了：不会自动恢复，人工才行
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Halted);
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Live, SavedMarksSurviveARestart) {
    auto cfg = account(7, 3);
    cfg.marks = {.day = kT0 / (86'400 * kSec), .day_start = 9'500 * kUsd, .peak = 12'000 * kUsd};
    Rig r(cfg);
    r.boot({}, 9'400 * kUsd); // 今天只亏 1%，但离峰值已经 21%
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Halted);
}

// 峰值自己不会降。不重置的话，回撤停机以后恢复多少次都马上又锁上，策略等于停死。
TEST(Live, ResumingADrawdownStartsThePeakOver) {
    auto cfg = account(7, 3);
    cfg.marks = {.day = kT0 / (86'400 * kSec), .day_start = 10'000 * kUsd, .peak = 12'000 * kUsd};
    for (bool flattened : {false, true}) { // 锁上以后人又平过仓：最严的原因变成人工，也一样
        SCOPED_TRACE(flattened);
        Rig r(cfg);
        r.boot({{1, 200}}, 10'000 * kUsd);
        r.tick(kSec);
        ASSERT_EQ(r.state(), CircuitState::Halted);
        if (flattened)
            r.admin(AdminCmd::Kind::Flatten, Scope::Strategy, 7);
        r.admin(AdminCmd::Kind::Resume, Scope::Account, 3); // 不是锁住的那一级，什么都不变
        EXPECT_EQ(r.rt().marks().peak, 12'000 * kUsd);
        r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
        EXPECT_EQ(r.rt().marks().peak, 10'000 * kUsd);
        EXPECT_EQ(r.rt().marks().day_start, 10'000 * kUsd); // 当日亏损照旧算
        EXPECT_EQ(r.desk.circuits().level(Scope::Strategy, 7), CircuitState::Active);
        r.market(450'000); // 从新的峰值再跌 10%，照样锁
        r.tick(kSec);
        EXPECT_EQ(r.desk.circuits().level(Scope::Strategy, 7), CircuitState::Halted);
    }
}

TEST(Live, ResumingAnythingElseKeepsThePeak) {
    auto cfg = account(7, 3);
    cfg.marks = {.day = kT0 / (86'400 * kSec), .day_start = 10'000 * kUsd, .peak = 10'500 * kUsd};
    Rig r(cfg);
    r.boot({}, 10'000 * kUsd); // 离峰值 4.8%，没到线
    r.admin(AdminCmd::Kind::Halt, Scope::Strategy, 7);
    r.tick(kSec);
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    EXPECT_EQ(r.desk.circuits().level(Scope::Strategy, 7), CircuitState::Active);
    EXPECT_EQ(r.rt().marks().peak, 10'500 * kUsd);
}

TEST(Live, LiquidationDistanceAndMarginRatio) {
    Rig r;
    r.boot({{1, -100}});
    r.target(-0.5);
    r.sync({{1, -100}}, 10'000 * kUsd, 530'000); // 空头，强平价在上方 6%
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.market(505'000); // 离强平价 4.95%
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Flatten);
    auto o = r.new_order();
    EXPECT_EQ(o.kind, OrderKind::Ioc);
    EXPECT_EQ(o.side, Side::Buy);
    EXPECT_EQ(o.qty, 100);

    Rig m;
    m.boot({{1, 100}});
    m.target(0.5);
    m.sync({{1, 100}}, 10'000 * kUsd, 0, 5'000 * kUsd);
    EXPECT_EQ(m.state(), CircuitState::ReduceOnly);
}

// 反手之后，快照里的强平价还是按旧方向算的。
TEST(Live, ALiquidationPriceForTheOldSideIsNotUsed) {
    Rig r;
    r.boot({{1, 100}});
    r.target(0.5);
    r.sync({{1, 100}}, 10'000 * kUsd, 400'000); // 多头，强平价在下方 20%
    r.take();
    r.target(-0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::Filled, 200);
    EXPECT_EQ(r.position(), -100);
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.sync({{1, -100}}, 10'000 * kUsd, 520'000); // 新的一份：上方 4%
    EXPECT_EQ(r.state(), CircuitState::Flatten);
}

// 盘口和标记价格两条流，断了哪一条都只许减仓。
TEST(Live, EitherFeedGoingQuietCountsAsStale) {
    for (bool bbo_alive : {true, false}) {
        SCOPED_TRACE(bbo_alive);
        auto cfg = account(7, 3);
        cfg.oms.limits.stale_after_ns = 5 * kSec;
        Rig r(cfg);
        r.boot({{1, 40}});
        for (int i = 0; i < 10; ++i) {
            r.now += kSec;
            if (bbo_alive)
                r.desk.on(Bbo{.recv_ts = r.now, .instrument_id = 1, .bid = 499'999, .ask = 500'001},
                          r.out);
            else
                r.desk.on(Funding{.recv_ts = r.now, .instrument_id = 1, .mark = 500'000}, r.out);
        }
        r.target(0.5);
        r.tick();
        EXPECT_EQ(r.count(CmdKind::New), 0u); // 不加仓
        r.target(0.0);
        EXPECT_EQ(r.count(CmdKind::New), 1u); // 减仓可以
    }
}

TEST(Live, TrapHoldsUntilTheStrategyIsReloaded) {
    Rig r;
    r.boot();
    r.target(0.5);
    r.report(r.new_order(), OrderStatus::New);
    auto status = [&](StrategyStatus::State s) {
        r.desk.on(StrategyStatus{.ts = r.now, .strategy_id = 7, .state = s}, r.out);
    };
    status(StrategyStatus::State::Trapped);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly);
    EXPECT_EQ(r.count(CmdKind::Cancel), 1u); // 会加仓的挂单同时撤掉
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly);
    status(StrategyStatus::State::Loaded);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly); // 重新加载不等于恢复
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Live, UnknownOrderTooLongTakesTheWholeVenueToReduceOnly) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.tick(5 * kSec);
    EXPECT_EQ(r.count(CmdKind::Query), 1u);
    r.tick(30 * kSec - 1);
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.tick(1);
    EXPECT_EQ(r.desk.circuits().level(Scope::Venue, 1), CircuitState::ReduceOnly);
    r.report(o, OrderStatus::Filled, 100);
    r.admin(AdminCmd::Kind::Resume, Scope::Venue, 1);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Live, OrderTheVenueNeverSaw) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.tick(5 * kSec);
    r.desk.on(NotFound{.recv_ts = r.now, .cl_id = o.cl_id, .account_id = 3, .instrument_id = 1},
              r.out);
    EXPECT_EQ(r.desk.circuits().level(Scope::Venue, 1), CircuitState::ReduceOnly);
    EXPECT_EQ(r.reasons().back(), Reason::OrderNotFound);
}

TEST(Live, RepeatedVenueRejects) {
    auto cfg = account(7, 3);
    cfg.risk.venue_rejects.limit = 3;
    Rig r(cfg);
    r.boot();
    r.target(0.5);
    auto reject = [&](RejectReason why) {
        r.now += kMs;
        auto o = r.new_order();
        r.report(o, OrderStatus::Rejected, 0, why);
        r.tick(10 * kMs); // 被拒几次，就歇它在路上那 1、2 毫秒的几倍
    };
    for (int i = 0; i < 5; ++i)
        reject(RejectReason::WouldCross); // 盘口动得快，不算
    reject(RejectReason::InsufficientFunds);
    reject(RejectReason::InsufficientFunds);
    auto o = r.new_order();
    r.report(o, OrderStatus::New); // 中间成功一次，重新数
    r.report(o, OrderStatus::Canceled);
    r.tick(kMs);
    reject(RejectReason::InsufficientFunds);
    reject(RejectReason::InsufficientFunds);
    EXPECT_EQ(r.state(), CircuitState::Active);
    auto last = r.new_order();
    r.report(last, OrderStatus::Rejected, 0, RejectReason::BadQty);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly);
    EXPECT_EQ(r.reasons().back(), Reason::VenueRejects);
    r.admin(AdminCmd::Kind::Resume, Scope::Strategy, 7); // 人工恢复后能重新下单，不会卡死
    EXPECT_EQ(r.state(), CircuitState::Active);
    r.tick(kMs);
    EXPECT_EQ(r.count(CmdKind::New), 1u);
}

TEST(Live, AVenueOutageFreezesAndThenResumesByItself) {
    Rig r;
    r.boot();
    r.target(0.5);
    auto o = r.new_order();
    r.report(o, OrderStatus::New);
    r.venue(MdStatus::State::Unavailable);
    EXPECT_EQ(r.state(), CircuitState::Unavailable);
    r.target(-0.5); // 新目标要撤单重下，但现在发什么都没用
    for (int i = 0; i < 60; ++i)
        r.tick(kSec);
    EXPECT_TRUE(r.take().empty()); // 快照也不要：要了也没人答
    r.now += kMs;
    r.venue(MdStatus::State::Ok);
    EXPECT_EQ(r.state(), CircuitState::Active);
    auto after = r.take();
    EXPECT_TRUE(std::any_of(after.begin(), after.end(),
                            [](const GatewayCmd& c) { return c.kind == CmdKind::Snapshot; }));
    EXPECT_EQ(r.reasons(), (std::vector{Reason::Recovering, Reason::VenueUnavailable,
                                        Reason::VenueUnavailable}));
}

// ---- 几个账户 ----

// 随机测试逮到过：恢复场所时，第一个账户赶在第二个账户把场所重新降级之前发出了加仓单。
TEST(Desk, AResumedVenueIsReviewedByEveryoneBeforeAnyoneTrades) {
    std::vector<GatewayCmd> out;
    Desk d({account(1, 11), account(2, 12)});
    std::int64_t now = kT0;
    d.start(now, out);
    auto quote = [&] {
        d.on(Bbo{.recv_ts = now, .instrument_id = 1, .bid = 499'999, .ask = 500'001}, out);
        d.on(Funding{.recv_ts = now, .instrument_id = 1, .mark = 500'000}, out);
    };
    auto target = [&](std::uint32_t strategy) {
        d.on(TargetWeight{.bar_close_ns = now,
                          .strategy_id = strategy,
                          .instrument_id = 1,
                          .n = 1,
                          .weight = 0.5},
             out);
    };
    quote();
    d.on(Tick{now += 2 * kSec}, out);
    for (std::uint32_t id : {11u, 12u})
        d.on(AccountState{.recv_ts = now,
                          .snapshot_id = now, // 编号就是要快照的时间
                          .account_id = id,
                          .equity = 10'000 * kUsd},
             out);
    target(2); // 账户 12 的单一直没有回音
    for (int i = 0; i < 40; ++i)
        d.on(Tick{now += kSec}, out);
    EXPECT_EQ(d.circuits().level(Scope::Venue, 1), CircuitState::ReduceOnly);
    target(1);
    out.clear();
    d.on(AdminCmd{.ts = now, .kind = AdminCmd::Kind::Resume, .scope = Scope::Venue, .scope_id = 1},
         out);
    EXPECT_EQ(d.circuits().level(Scope::Venue, 1), CircuitState::ReduceOnly);
    EXPECT_TRUE(std::none_of(out.begin(), out.end(),
                             [](const GatewayCmd& c) { return c.kind == CmdKind::New; }));
}

namespace {
// 同一家场所的两个账户：策略 1 是账户 11，策略 2 是账户 12。都已经恢复完，有行情。
struct Two {
    std::vector<GatewayCmd> out;
    Desk d;
    std::int64_t now = kT0;

    Two(AccountConfig a, AccountConfig b) : d({std::move(a), std::move(b)}) {
        d.start(now, out);
        quote(500'000);
        d.on(Tick{now += 2 * kSec}, out);
    }
    void quote(std::int64_t mark) {
        for (std::uint32_t id : {1u, 2u}) {
            d.on(Bbo{.recv_ts = now, .instrument_id = id, .bid = mark - 1, .ask = mark + 1}, out);
            d.on(Funding{.recv_ts = now, .instrument_id = id, .mark = mark}, out);
        }
    }
    void snapshot(std::uint32_t account_id, std::int64_t position, std::int64_t liq = 0) {
        d.on(AccountState{.recv_ts = now,
                          .snapshot_id = now,
                          .account_id = account_id,
                          .n_positions = 1,
                          .equity = 10'000 * kUsd},
             out);
        d.on(PositionState{.recv_ts = now,
                           .snapshot_id = now,
                           .account_id = account_id,
                           .instrument_id = 1,
                           .position = position,
                           .liq_price = liq},
             out);
    }
    void target(std::uint32_t strategy, std::vector<double> weights) {
        for (std::uint32_t i = 0; i < weights.size(); ++i)
            d.on(TargetWeight{.bar_close_ns = now,
                              .strategy_id = strategy,
                              .instrument_id = i + 1,
                              .index = i,
                              .n = static_cast<std::uint32_t>(weights.size()),
                              .weight = weights[i]},
                 out);
    }
    std::vector<OrderRequest> orders(std::uint32_t account_id) {
        std::vector<OrderRequest> r;
        for (const auto& c : out)
            if (c.kind == CmdKind::New && c.account_id == account_id)
                r.push_back(c.order);
        out.clear();
        return r;
    }
};
AccountConfig rated(std::uint32_t strategy, std::uint32_t account_id, int venue_orders) {
    auto a = account(strategy, account_id, {perp(1), perp(2)});
    a.oms.limits.venue_orders_per_window = venue_orders;
    a.oms.limits.max_consecutive_rejects = 2;
    return a;
}
} // namespace

// 场所的频率是合起来数的。别的账户占满了，不能挡住快被强平的账户平仓。
TEST(Desk, FlattenIsNotHeldUpByOtherAccountsOrders) {
    Two t(rated(1, 11, 2), rated(2, 12, 2));
    t.snapshot(11, 0);
    t.snapshot(12, 100, 474'000);
    t.target(2, {0.5, 0.0});
    t.target(1, {0.2, 0.2}); // 两张，占满
    EXPECT_EQ(t.orders(11).size(), 2u);
    t.now += kSec;
    t.quote(498'000); // 账户 12 离强平价 4.8%
    t.d.on(Tick{t.now += 100 * kMs}, t.out);
    EXPECT_EQ(t.d.account(12).oms().state(), CircuitState::Flatten);
    auto close = t.orders(12);
    ASSERT_EQ(close.size(), 1u);
    EXPECT_EQ(close[0].qty, 100);
}

// 被别人挤掉的普通单：有名额就发，不等 60 秒；也不能算成自己连续被拒而降级。
TEST(Desk, OrdersCrowdedOutByOthersGoAsSoonAsThereIsRoom) {
    Two t(rated(1, 11, 2), rated(2, 12, 2));
    t.snapshot(11, 0);
    t.snapshot(12, 0);
    t.target(1, {0.2, 0.2});
    const std::int64_t full = t.now;
    t.out.clear();
    for (int i = 0; i < 5; ++i) { // 五个新目标都被挤掉，上限是连续两次
        t.d.on(Tick{t.now += kSec}, t.out);
        t.target(2, {0.1 + 0.05 * i, 0.0});
    }
    EXPECT_TRUE(t.orders(12).empty());
    EXPECT_EQ(t.d.account(12).oms().counters().last_risk_verdict, quant::risk::Verdict::VenueRate);
    EXPECT_EQ(t.d.account(12).oms().state(), CircuitState::Active);
    t.d.on(Tick{t.now = full + 10 * kSec - 1}, t.out);
    EXPECT_TRUE(t.orders(12).empty());
    t.d.on(Tick{t.now += 1}, t.out);
    EXPECT_EQ(t.orders(12).size(), 1u);
}

// 自己的策略级频率在平仓时仍然管着，但也是一有名额就接着平。
TEST(Desk, AFlattenInSlicesContinuesWhenItsOwnWindowFrees) {
    auto b = rated(2, 12, 100);
    b.oms.limits.strategy_orders_per_window = 2;
    b.oms.limits.instruments[1].max_order_qty = 30;
    Two t(rated(1, 11, 100), b);
    t.snapshot(11, 0);
    t.snapshot(12, 100);
    t.out.clear();
    const std::int64_t begin = t.now;
    t.d.on(
        AdminCmd{
            .ts = t.now, .kind = AdminCmd::Kind::Flatten, .scope = Scope::Account, .scope_id = 12},
        t.out);
    std::vector<std::int64_t> qty, at;
    while (t.now < begin + 15 * kSec) {
        for (const auto& o : t.orders(12)) {
            qty.push_back(o.qty);
            at.push_back((t.now - begin) / kSec);
            Exec e{.recv_ts = t.now, .account_id = 12, .report = {}};
            e.report.cl_id = o.cl_id;
            e.report.instrument_id = 1;
            e.report.status = OrderStatus::Filled;
            e.report.side = o.side;
            e.report.fill_price = o.price;
            e.report.fill_qty = o.qty;
            t.d.on(e, t.out);
        }
        t.d.on(Tick{t.now += 100 * kMs}, t.out);
    }
    EXPECT_EQ(qty, (std::vector<std::int64_t>{30, 30, 30, 10}));
    EXPECT_EQ(at, (std::vector<std::int64_t>{0, 0, 10, 10}));
}

// 窗口长度不同时取最长的，和账户的先后顺序无关。
TEST(Desk, TheVenueUsesTheLongestRateWindow) {
    for (bool longest_first : {true, false}) {
        SCOPED_TRACE(longest_first);
        auto a = rated(1, 11, 1), b = rated(2, 12, 1);
        (longest_first ? a : b).oms.rate_window_ns = 20 * kSec;
        Two t(a, b);
        t.snapshot(11, 0);
        t.snapshot(12, 0);
        t.target(1, {0.2, 0.0});
        EXPECT_EQ(t.orders(11).size(), 1u);
        const std::int64_t sent = t.now;
        t.now += 15 * kSec;
        t.quote(500'000);
        t.target(2, {0.2, 0.0});
        EXPECT_TRUE(t.orders(12).empty());
        t.d.on(Tick{t.now = sent + 20 * kSec}, t.out);
        EXPECT_EQ(t.orders(12).size(), 1u);
    }
}

TEST(Desk, ScopesReachTheRightAccounts) {
    std::vector<GatewayCmd> out;
    Desk d({account(1, 11), account(2, 12), account(3, 13, {perp(5, "hyperliquid")})});
    d.start(kT0, out);
    ASSERT_EQ(out.size(), 3u); // 每个账户各撤各的
    d.on(AdminCmd{.ts = kT0, .kind = AdminCmd::Kind::Flatten, .scope = Scope::Venue, .scope_id = 1},
         out);
    EXPECT_EQ(d.account(11).oms().state(), CircuitState::Flatten);
    EXPECT_EQ(d.account(12).oms().state(), CircuitState::Flatten);
    EXPECT_EQ(d.account(13).oms().state(), CircuitState::Halted); // 只是还在恢复
    EXPECT_EQ(d.bad_admin_cmds(), 0u);
    d.on(AdminCmd{.ts = kT0, .kind = AdminCmd::Kind::Halt, .scope = Scope::Strategy, .scope_id = 9},
         out);
    EXPECT_EQ(d.bad_admin_cmds(), 1u); // 写错了号：不能让人以为已经停了
    EXPECT_THROW(d.account(99), std::out_of_range);
}

TEST(Desk, RejectsConfigsThatCannotBeSafe) {
    auto bad = [](auto change) {
        auto a = account(1, 11);
        change(a);
        EXPECT_THROW(Desk({a}), std::invalid_argument);
    };
    bad([](AccountConfig& a) { a.oms.strategy_id = 0; });
    bad([](AccountConfig& a) { a.oms.venue = Venue::Hyperliquid; });
    bad([](AccountConfig& a) { a.instruments.push_back(a.instruments[0]); });
    bad([](AccountConfig& a) { a.instruments.clear(); });
    bad([](AccountConfig& a) { a.snapshot_every_ns = 0; });
    bad([](AccountConfig& a) { a.cancel_quiet_ns = a.step_timeout_ns; });
    bad([](AccountConfig& a) { a.risk.day_loss.limit = 0; });
    EXPECT_THROW(Desk({account(1, 11), account(1, 12)}), std::invalid_argument);
    EXPECT_THROW(Desk({account(1, 11), account(2, 11)}), std::invalid_argument);
}

// ---- 停用、下线、运行中加账户 ----

TEST(Offline, DisableFlattensDropsTheOldTargetAndEnableWaitsForANewOne) {
    Rig r;
    r.boot({{1, 40}});
    r.target(0.5); // 目标 100，已有 40
    auto open = r.new_order();
    r.report(open, OrderStatus::New);
    r.admin(AdminCmd::Kind::DisableStrategy, Scope::Strategy, 7);
    EXPECT_EQ(r.count(CmdKind::Cancel), 1u); // 加仓的挂单先撤
    r.report(open, OrderStatus::Canceled);
    auto flat = r.new_order();
    EXPECT_EQ(flat.side, Side::Sell);
    EXPECT_EQ(flat.kind, OrderKind::Ioc);
    EXPECT_EQ(flat.qty, 40);
    r.report(flat, OrderStatus::Filled, 40);
    EXPECT_EQ(r.position(), 0);
    EXPECT_TRUE(r.rt().disabled());
    EXPECT_FALSE(r.rt().retired()); // 停用不是下线，账户还在

    r.now += kMin;
    r.market();
    r.target(0.5); // 停用期间的目标不收
    r.tick(100 * kMs);
    EXPECT_EQ(r.count(CmdKind::New), 0u);
    r.admin(AdminCmd::Kind::EnableStrategy, Scope::Strategy, 7);
    r.tick(100 * kMs);
    EXPECT_EQ(r.count(CmdKind::New), 0u); // 旧目标不会复活
    r.target(0.2, r.now + 1);
    EXPECT_EQ(r.new_order().qty, 40);
}

TEST(Offline, DisabledSurvivesARestartAndBeatsAHalt) {
    auto a = account(7, 3);
    a.disabled = true;
    Rig r(a);
    r.boot({{1, 40}});
    r.admin(AdminCmd::Kind::Halt, Scope::Strategy, 7);
    r.tick(100 * kMs);
    EXPECT_EQ(r.state(), CircuitState::Flatten);
}

TEST(Offline, EnableNeedsAStrategyScope) {
    Rig r;
    r.boot();
    r.admin(AdminCmd::Kind::DisableStrategy, Scope::Account, 3);
    EXPECT_EQ(r.desk.bad_admin_cmds(), 1u);
    EXPECT_FALSE(r.rt().disabled());
}

TEST(Offline, UnloadedLeavesOnlyAfterThePositionIsGone) {
    Rig r;
    r.boot({{1, 40}});
    r.target(0.2);
    r.take();
    r.desk.on(
        StrategyStatus{.ts = r.now, .strategy_id = 7, .state = StrategyStatus::State::Unloaded},
        r.out);
    auto flat = r.new_order();
    EXPECT_EQ(flat.qty, 40);
    EXPECT_EQ(r.desk.accounts().size(), 1u);
    EXPECT_TRUE(r.desk.take_unloaded().empty());
    r.report(flat, OrderStatus::Filled, 40);
    EXPECT_TRUE(r.desk.accounts().empty());
    const auto gone = r.desk.take_unloaded();
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_EQ(gone[0].strategy_id, 7u);
    EXPECT_EQ(gone[0].account_id, 3u);
    EXPECT_TRUE(gone[0].leftovers.empty());
    EXPECT_EQ(r.desk.circuits().effective(Venue::BinanceUm, 3, 7), CircuitState::Active);

    // 同一个号可以再来，从头走一遍恢复
    r.desk.add(account(7, 3), r.now, r.out);
    EXPECT_EQ(r.count(CmdKind::CancelAll), 1u);
    EXPECT_EQ(r.rt().phase(), Phase::Reconciling);
}

TEST(Offline, UnloadedBeforeTheSnapshotStillWaitsForIt) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.market();
    r.desk.on(
        StrategyStatus{.ts = r.now, .strategy_id = 7, .state = StrategyStatus::State::Unloaded},
        r.out);
    EXPECT_EQ(r.desk.accounts().size(), 1u); // 还不知道有没有持仓，不能走
    r.tick(2 * kSec);
    r.snapshot({{1, 40}});
    auto flat = r.new_order();
    r.report(flat, OrderStatus::Filled, 40);
    EXPECT_TRUE(r.desk.accounts().empty());
}

// 配置里漏写了一个品种：它的仓位还在账户里，网关只能用别的编号报上来，我们平不掉。
// 这时说「已经下线」，名单上就没有这个账户了，仓位从此没人管。
TEST(Offline, APositionWeCannotNameKeepsTheAccount) {
    Rig r;
    r.boot({{0, 499'900'000}});
    r.desk.on(
        StrategyStatus{.ts = r.now, .strategy_id = 7, .state = StrategyStatus::State::Unloaded},
        r.out);
    r.tick(100 * kMs);
    ASSERT_EQ(r.desk.accounts().size(), 1u);
    EXPECT_TRUE(r.desk.take_unloaded().empty());
    r.sync({{0, 499'900'000}});
    ASSERT_EQ(r.desk.accounts().size(), 1u);
    EXPECT_TRUE(r.desk.circuits().tripped(Scope::Account, 3, Reason::ReconcileDiff)); // 停着告警
    r.sync({}); // 人在交易所平掉了
    EXPECT_TRUE(r.desk.accounts().empty());
    EXPECT_EQ(r.desk.take_unloaded().size(), 1u);
}

// 场所正断着的时候加进来：不能以为撤单已经送到了。行情也要补给它，不然要等下一条才能下单。
TEST(Offline, AnAccountAddedLaterKnowsWhatHappenedBefore) {
    Desk d({});
    std::vector<GatewayCmd> out;
    auto venue = [&](MdStatus::State s, std::int64_t at) {
        d.on(MdStatus{.recv_ts = at, .venue = Venue::BinanceUm, .state = s}, out);
    };
    d.on(Bbo{.recv_ts = kT0, .instrument_id = 1, .bid = 499'999, .ask = 500'001}, out);
    d.on(Funding{.recv_ts = kT0, .instrument_id = 1, .mark = 500'000}, out);
    venue(MdStatus::State::Unavailable, kT0);
    d.add(account(7, 3), kT0, out);
    d.on(Tick{kT0 + 5 * kSec}, out);
    EXPECT_TRUE(out.empty());
    venue(MdStatus::State::Ok, kT0 + 6 * kSec);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].kind, CmdKind::CancelAll);
    d.on(Tick{kT0 + 8 * kSec}, out);
    ASSERT_EQ(out.back().kind, CmdKind::Snapshot);
    d.on(AccountState{.recv_ts = kT0 + 8 * kSec,
                      .snapshot_id = static_cast<std::int64_t>(out.back().order.cl_id),
                      .account_id = 3,
                      .equity = 10'000 * kUsd},
         out);
    out.clear();
    d.on(TargetWeight{.bar_close_ns = kT0 + 8 * kSec,
                      .strategy_id = 7,
                      .instrument_id = 1,
                      .n = 1,
                      .weight = 0.2},
         out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].order.qty, 40);
    EXPECT_THROW(d.add(account(7, 4), kT0, out), std::invalid_argument);
    EXPECT_THROW(d.add(account(8, 3), kT0, out), std::invalid_argument);
    EXPECT_TRUE(d.has(Scope::All, 0));
}

// 剩下的零头交易所不收，账户照样让出来。下一个策略不交易这个品种时，不能把它当成来路不明的仓位。
TEST(Offline, LeftoversTooSmallToCloseDoNotLockTheNextStrategy) {
    Rig r;
    r.boot({{1, 1}}); // 50 美元，最小名义是 100
    r.desk.on(
        StrategyStatus{.ts = r.now, .strategy_id = 7, .state = StrategyStatus::State::Unloaded},
        r.out);
    auto gone = r.desk.take_unloaded();
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_EQ(gone[0].leftovers, (std::map<std::uint32_t, std::int64_t>{{1, 1}}));

    auto next = account(8, 3, {perp(2)});
    next.leftovers = gone[0].leftovers;
    r.desk.add(next, r.now, r.out);
    r.market(500'000, 2);
    r.tick(2 * kSec);
    r.snapshot({{1, 1}});
    r.sync({{1, 1}});
    EXPECT_EQ(r.rt().phase(), Phase::WaitingTarget);
    EXPECT_EQ(r.state(), CircuitState::ReduceOnly); // 在等第一个目标，不是停机
    // 它也下线了，零头还在，要接着往下传
    r.desk.on(
        StrategyStatus{.ts = r.now, .strategy_id = 8, .state = StrategyStatus::State::Unloaded},
        r.out);
    gone = r.desk.take_unloaded();
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_EQ(gone[0].leftovers, (std::map<std::uint32_t, std::int64_t>{{1, 1}}));

    // 多了一点就不是那个零头了
    r.desk.add(next, r.now, r.out);
    r.tick(2 * kSec);
    r.snapshot({{1, 2}});
    r.tick(kSec);
    EXPECT_EQ(r.state(), CircuitState::Halted);
}

// ---- 随机事件序列 ----

namespace {

// 假场所：命令、回报、快照各有随机延迟。回报按顺序到（和网关的约定一样），
// 快照走另一条路，可能比更早的成交回报先到，也可能晚到超时，晚到下一次请求之后。
// 断线期间到的命令直接丢掉，不会有任何回报。
class FakeVenue {
public:
    FakeVenue(std::uint64_t seed, bool lose_reports) : rng_(seed), lose_(lose_reports) {}

    struct Resting {
        OrderRequest order;
        std::int64_t left;
    };
    std::map<std::uint32_t, std::map<std::uint32_t, std::int64_t>> position; // 账户 → 品种 → 持仓
    std::map<std::uint32_t, std::map<std::uint64_t, Resting>> orders;
    std::map<std::uint32_t, std::int64_t> mark;
    std::set<Venue> down;
    int lost = 0, dropped = 0;

    static Venue venue_of(std::uint32_t account) {
        return account == 13 ? Venue::Hyperliquid : Venue::BinanceUm;
    }

    std::int64_t rand(std::int64_t n) {
        return static_cast<std::int64_t>(rng_() % static_cast<std::uint64_t>(n));
    }
    bool chance(int percent) { return rand(100) < percent; }

    void send(const GatewayCmd& c, std::int64_t now) {
        // 同一个账户的命令按顺序到
        auto& last = cmd_clock_[c.account_id];
        last = std::max(last, now + rand(400) * kMs);
        inbox_.emplace(std::pair{last, ++seq_}, c);
    }
    // 走到 now：处理到期的命令、随机成交，返回到期的消息。
    std::vector<Msg> step(std::int64_t now) {
        while (!inbox_.empty() && inbox_.begin()->first.first <= now) {
            handle(inbox_.begin()->second, now);
            inbox_.erase(inbox_.begin());
        }
        for (auto& [account, book] : orders)
            for (auto it = book.begin(); it != book.end();) {
                bool done = false;
                if (chance(3))
                    done = fill(account, it->second,
                                chance(50) ? it->second.left : 1 + rand(it->second.left), now);
                it = done ? book.erase(it) : std::next(it);
            }
        std::vector<Msg> due;
        while (!outbox_.empty() && outbox_.begin()->first.first <= now) {
            for (Msg m : outbox_.begin()->second) {
                std::visit(
                    [&](auto& x) {
                        if constexpr (requires { x.recv_ts; })
                            x.recv_ts = now;
                    },
                    m);
                due.push_back(m);
            }
            outbox_.erase(outbox_.begin());
        }
        return due;
    }
    bool idle() const { return inbox_.empty() && outbox_.empty(); }

private:
    void post(std::int64_t at, std::vector<Msg> batch) {
        outbox_.emplace(std::pair{at, ++seq_}, std::move(batch));
    }
    void report(std::uint32_t account, const OrderRequest& o, OrderStatus status, std::int64_t qty,
                std::int64_t now, RejectReason reason = RejectReason::None) {
        if (lose_ && qty > 0 && chance(5)) {
            ++lost;
            return;
        }
        Exec e{.recv_ts = 0, .account_id = account, .report = {}};
        e.report = {.ts_ns = now,
                    .cl_id = o.cl_id,
                    .instrument_id = o.instrument_id,
                    .status = status,
                    .reason = reason,
                    .side = o.side,
                    .is_maker = o.kind == OrderKind::PostOnly,
                    .fill_price = o.price,
                    .fill_qty = qty,
                    .fee = 0};
        auto& last = report_clock_[account];
        last = std::max(last, now + rand(chance(5) ? 3'000 : 300) * kMs); // 偶尔慢 3 秒
        post(last, {e});
    }
    bool fill(std::uint32_t account, Resting& r, std::int64_t qty, std::int64_t now) {
        position[account][r.order.instrument_id] += r.order.side == Side::Buy ? qty : -qty;
        r.left -= qty;
        report(account, r.order, r.left ? OrderStatus::PartiallyFilled : OrderStatus::Filled, qty,
               now);
        return r.left == 0;
    }
    void handle(const GatewayCmd& c, std::int64_t now) {
        if (down.contains(venue_of(c.account_id))) {
            ++dropped;
            return;
        }
        auto& book = orders[c.account_id];
        switch (c.kind) {
        case CmdKind::New: {
            seen_.insert(c.order.cl_id);
            if (chance(4)) {
                report(c.account_id, c.order, OrderStatus::Rejected, 0, now,
                       RejectReason::WouldCross);
                break;
            }
            report(c.account_id, c.order, OrderStatus::New, 0, now);
            Resting r{c.order, c.order.qty};
            if (c.order.kind == OrderKind::PostOnly) {
                book.emplace(c.order.cl_id, r);
            } else {
                bool done = false;
                if (chance(80))
                    done = fill(c.account_id, r, chance(50) ? r.left : 1 + rand(r.left), now);
                if (!done)
                    report(c.account_id, c.order, OrderStatus::Canceled, 0, now);
            }
            break;
        }
        case CmdKind::Cancel:
            if (auto it = book.find(c.order.cl_id); it != book.end()) {
                report(c.account_id, it->second.order, OrderStatus::Canceled, 0, now);
                book.erase(it);
            } else {
                report(c.account_id, c.order, OrderStatus::Rejected, 0, now,
                       RejectReason::UnknownOrder);
            }
            break;
        case CmdKind::CancelAll:
            for (const auto& [id, r] : book)
                report(c.account_id, r.order, OrderStatus::Canceled, 0, now);
            book.clear();
            break;
        case CmdKind::Query:
            if (auto it = book.find(c.order.cl_id); it != book.end()) {
                report(c.account_id, it->second.order, OrderStatus::New, 0, now);
            } else if (!seen_.contains(c.order.cl_id)) {
                post(now + rand(300) * kMs, {NotFound{.recv_ts = 0,
                                                      .cl_id = c.order.cl_id,
                                                      .account_id = c.account_id,
                                                      .instrument_id = c.order.instrument_id}});
            } // 已经结束的：最终回报还在路上，这里不重复发
            break;
        case CmdKind::Snapshot: {
            const auto request = static_cast<std::int64_t>(c.order.cl_id);
            std::vector<Msg> batch;
            AccountState a{.exch_ts = now,
                           .recv_ts = 0,
                           .snapshot_id = request,
                           .account_id = c.account_id,
                           .n_positions = 0,
                           .wallet = 10'000 * kUsd,
                           .equity = 10'000 * kUsd};
            for (auto [id, qty] : position[c.account_id])
                if (qty != 0) {
                    ++a.n_positions;
                    batch.push_back(PositionState{.recv_ts = 0,
                                                  .snapshot_id = request,
                                                  .account_id = c.account_id,
                                                  .instrument_id = id,
                                                  .position = qty});
                }
            batch.insert(batch.begin(), a);
            post(now + rand(chance(5) ? 12'000 : 500) * kMs, std::move(batch)); // 偶尔慢到超时
            break;
        }
        }
    }

    std::mt19937_64 rng_;
    bool lose_;
    std::uint64_t seq_ = 0;
    std::set<std::uint64_t> seen_; // 到过的单
    std::map<std::uint32_t, std::int64_t> cmd_clock_, report_clock_;
    std::map<std::pair<std::int64_t, std::uint64_t>, GatewayCmd> inbox_;
    std::map<std::pair<std::int64_t, std::uint64_t>, std::vector<Msg>> outbox_;
};

struct Outcome {
    std::string log; // 全部命令和熔断事件，用来比两次运行
    int orders = 0, restarts = 0, recovered = 0, reduce_only_orders = 0, restricted_steps = 0;
    int diffs = 0, lost = 0, dropped = 0, late_snapshots = 0;
    int unnoticed = 0; // 最后仍然对不上、却没有任何反应的账户
};

// 跑 minutes 分钟，再留三分钟让一切落定，核对两边的持仓。
Outcome play(std::uint64_t seed, int minutes, bool lose_reports) {
    Outcome res;
    FakeVenue venue(seed, lose_reports);
    std::mt19937_64 rng(seed * 977 + 1);
    auto rand = [&](int n) { return static_cast<int>(rng() % static_cast<std::uint64_t>(n)); };
    auto configs = [](std::uint32_t boot) {
        std::vector<AccountConfig> c{account(1, 11, {perp(1), perp(2)}),
                                     account(2, 12, {perp(1), perp(2)}),
                                     account(3, 13, {perp(5, "hyperliquid")})};
        for (auto& a : c) {
            a.oms.start_sec += boot;
            a.oms.retry_ns = 5 * kSec;
        }
        return c;
    };
    auto desk = std::make_unique<Desk>(configs(0));
    std::vector<GatewayCmd> out;
    std::map<std::uint64_t, bool> may_add; // 每张发出的单，发的时候允不允许加仓
    std::set<std::uint64_t> ids;
    std::int64_t now = kT0;
    for (std::uint32_t id : {1u, 2u, 5u})
        venue.mark[id] = 500'000;

    auto send = [&] {
        for (const auto& c : out) {
            res.log += std::to_string(c.sent_ns) + "," + std::to_string(static_cast<int>(c.kind)) +
                       "," + std::to_string(c.account_id) + "," + std::to_string(c.order.cl_id) +
                       "," + std::to_string(c.order.price) + "," + std::to_string(c.order.qty) +
                       "\n";
            venue.send(c, now);
        }
    };
    auto feed = [&](const Msg& m) {
        std::map<std::uint32_t, std::pair<CircuitState, Phase>> before;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::int64_t> pos;
        for (const auto& a : desk->accounts()) {
            std::uint32_t id = a->config().oms.account_id;
            before[id] = {a->oms().state(), a->phase()};
            for (const auto& i : a->config().instruments)
                pos[{id, i.id}] = a->oms().position(i.id);
        }
        const auto* exec = std::get_if<Exec>(&m);
        out.clear();
        desk->on(m, out);
        for (const auto& a : desk->accounts()) {
            std::uint32_t id = a->config().oms.account_id;
            auto [was, phase] = before[id];
            // 一次调用里状态可能中途变，所以只有前后都不许的才算违规
            CircuitState is = a->oms().state();
            bool may_send = was == CircuitState::Active || is == CircuitState::Active ||
                            was == CircuitState::ReduceOnly || is == CircuitState::ReduceOnly ||
                            was == CircuitState::Flatten || is == CircuitState::Flatten;
            bool may_grow = was == CircuitState::Active || is == CircuitState::Active;
            res.restricted_steps += !may_grow;
            if (was == CircuitState::Unavailable && is == CircuitState::Unavailable)
                EXPECT_TRUE(std::none_of(out.begin(), out.end(), [&](const GatewayCmd& c) {
                    return c.account_id == id;
                })) << "场所不可用时发了命令";
            for (const auto& c : out) {
                if (c.account_id != id || c.kind != CmdKind::New)
                    continue;
                ++res.orders;
                EXPECT_TRUE(ids.insert(c.order.cl_id).second) << "撞号";
                EXPECT_TRUE(may_send) << "停机或场所不可用时发了新单";
                may_add[c.order.cl_id] = may_grow;
                if (!may_grow) {
                    ++res.reduce_only_orders;
                    // 对账有差异时，平仓按交易所那边的持仓算
                    std::int64_t p = a->oms().venue_position(c.order.instrument_id);
                    EXPECT_TRUE(c.order.side == Side::Buy ? p < 0 : p > 0) << "只减仓时发了加仓单";
                    EXPECT_LE(c.order.qty, std::abs(p));
                }
            }
            if (phase == Phase::Reconciling) {
                if (a->phase() != Phase::Reconciling) { // 刚恢复：和交易所一致
                    ++res.recovered;
                    for (const auto& i : a->config().instruments)
                        EXPECT_EQ(a->oms().position(i.id), venue.position[id][i.id])
                            << "恢复后持仓不对";
                    EXPECT_TRUE(venue.orders[id].empty()) << "恢复后交易所还有旧的挂单";
                }
                continue;
            }
            for (const auto& i : a->config().instruments) {
                std::int64_t p0 = pos[{id, i.id}], p1 = a->oms().position(i.id);
                if (p0 != p1)
                    ASSERT_TRUE(exec) << "持仓只能跟着成交变";
                std::int64_t diff = a->oms().venue_diff(i.id);
                p0 += diff, p1 += diff; // 只看交易所那边的仓位有没有变大；成交不会改差额
                if (std::abs(p1) > std::abs(p0) || (p0 != 0 && (p0 > 0) != (p1 > 0) && p1 != 0)) {
                    ASSERT_TRUE(exec);
                    EXPECT_TRUE(may_add[exec->report.cl_id]) << "只减仓时发的单把仓位变大了";
                }
            }
        }
        send();
        for (const auto& e : desk->circuits().take_events()) {
            res.log += std::to_string(e.ts_ns) + " " + describe(e) + "\n";
            res.diffs += e.cause.reason == Reason::ReconcileDiff;
        }
    };
    // 断线要过一会儿才被发现，这段时间里发的命令已经丢了
    std::map<Venue, std::int64_t> notice;
    auto status = [&](Venue v, MdStatus::State s) {
        feed(MdStatus{.recv_ts = now, .venue = v, .instrument_id = 0, .state = s});
    };
    auto set_status = [&](Venue v, MdStatus::State s) {
        if (s == MdStatus::State::Unavailable) {
            if (venue.down.insert(v).second)
                notice[v] = now + rand(3'000) * kMs;
            return;
        }
        if (venue.down.erase(v) && notice.erase(v)) // 断过就一定会报，哪怕已经好了
            status(v, MdStatus::State::Unavailable);
        status(v, s);
    };
    auto count_late = [&] {
        for (const auto& a : desk->accounts())
            res.late_snapshots += static_cast<int>(a->counters().late_snapshots);
    };
    auto restart = [&](std::uint32_t boot) {
        // 进程崩溃：本地状态全丢，路上的回报和交易所的挂单都还在
        if (desk)
            count_late();
        desk = std::make_unique<Desk>(configs(boot));
        out.clear();
        desk->start(now, out);
        send();
        for (Venue v : venue.down) // 新进程不知道场所断着，要自己再发现一次
            notice[v] = now + rand(3'000) * kMs;
    };
    restart(0);

    const std::int64_t end = kT0 + minutes * kMin, settle = end + 3 * kMin;
    std::uint32_t boot = 0;
    while (now < settle) {
        now += 200 * kMs;
        bool calm = now >= end; // 最后三分钟：不再有新的意外
        if (now % kSec == 0)
            for (auto& [id, mark] : venue.mark) {
                mark += rand(41) - 20;
                feed(Bbo{.recv_ts = now, .instrument_id = id, .bid = mark - 1, .ask = mark + 1});
                feed(Funding{.recv_ts = now, .instrument_id = id, .mark = mark});
            }
        for (const auto& m : venue.step(now))
            feed(m);
        if (!calm && now % (10 * kSec) == 0) {
            std::uint32_t s = 1 + static_cast<std::uint32_t>(rand(3));
            auto weight = [&] { return (rand(101) - 50) / 100.0; };
            if (s == 3) {
                feed(TargetWeight{.bar_close_ns = now,
                                  .strategy_id = 3,
                                  .instrument_id = 5,
                                  .n = 1,
                                  .weight = weight()});
            } else {
                feed(TargetWeight{.bar_close_ns = now,
                                  .strategy_id = s,
                                  .instrument_id = 1,
                                  .n = 2,
                                  .weight = weight()});
                if (rand(10)) // 偶尔缺一条
                    feed(TargetWeight{.bar_close_ns = now,
                                      .strategy_id = s,
                                      .instrument_id = 2,
                                      .index = 1,
                                      .n = 2,
                                      .weight = weight()});
            }
        }
        if (!calm && rand(100) == 0) {
            auto kind = static_cast<AdminCmd::Kind>(rand(4));
            auto scope = static_cast<Scope>(rand(4));
            std::uint32_t id = scope == Scope::All     ? 0
                               : scope == Scope::Venue ? 1 + static_cast<std::uint32_t>(rand(2))
                                                       : (scope == Scope::Account ? 11 : 1) +
                                                             static_cast<std::uint32_t>(rand(3));
            feed(AdminCmd{.ts = now, .kind = kind, .scope = scope, .scope_id = id});
        }
        // 人工恢复得勤一点，否则很快就全停了
        if (!calm && now % (20 * kSec) == 0)
            for (int scope = 0; scope < 4; ++scope)
                for (std::uint32_t id : {0u, 1u, 2u, 3u, 11u, 12u, 13u})
                    if (desk->has(static_cast<Scope>(scope), id))
                        feed(AdminCmd{.ts = now,
                                      .kind = AdminCmd::Kind::Resume,
                                      .scope = static_cast<Scope>(scope),
                                      .scope_id = id});
        if (!calm && rand(150) == 0) {
            Venue v = rand(2) ? Venue::BinanceUm : Venue::Hyperliquid;
            set_status(v, static_cast<MdStatus::State>(rand(3)));
        }
        for (Venue v : {Venue::BinanceUm, Venue::Hyperliquid})
            if (auto it = notice.find(v); it != notice.end() && it->second <= now) {
                notice.erase(it);
                status(v, MdStatus::State::Unavailable);
            }
        if (now == end || now % (30 * kSec) == 0) // 坏掉的场所过一会儿会好
            for (Venue v : {Venue::BinanceUm, Venue::Hyperliquid})
                set_status(v, MdStatus::State::Ok);
        if (!calm && rand(600) == 0)
            feed(StrategyStatus{.ts = now,
                                .strategy_id = 1 + static_cast<std::uint32_t>(rand(3)),
                                .state = static_cast<StrategyStatus::State>(rand(2))});
        if (!calm && rand(1'500) == 0) {
            ++res.restarts;
            restart(++boot);
        }
        if (!calm && rand(1'000) == 0) { // 不重启进程，让一个账户重新恢复一遍
            ++res.restarts;
            out.clear();
            desk->account(11 + static_cast<std::uint32_t>(rand(3))).start(now, out);
            send();
        }
        feed(Tick{now});
    }
    res.lost = venue.lost;
    res.dropped = venue.dropped;
    count_late();
    for (const auto& a : desk->accounts()) {
        std::uint32_t id = a->config().oms.account_id;
        bool same = true;
        for (const auto& i : a->config().instruments)
            same &= a->oms().position(i.id) == venue.position[id][i.id];
        // 丢的正好是最后一笔成交时，那张单会一直是 Unknown，场所只许减仓，也算发现了
        bool noticed = a->oms().state() >= CircuitState::Halted ||
                       (a->oms().state() == CircuitState::ReduceOnly &&
                        a->oms().oldest_unknown(now).instrument_id != 0);
        res.unnoticed += !same && !noticed;
        if (!lose_reports)
            EXPECT_TRUE(same) << "账户 " << id << " 最后两边的持仓不一致";
    }
    return res;
}

} // namespace

TEST(Random, InvariantsHoldThroughHaltsOutagesAndRestarts) {
    Outcome sum;
    for (std::uint64_t seed = 1; seed <= 30; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        auto r = play(seed, 20, false);
        ASSERT_FALSE(HasFailure());
        EXPECT_EQ(r.diffs, 0) << "没有丢过回报，却报了对账差异";
        sum.orders += r.orders;
        sum.restarts += r.restarts;
        sum.recovered += r.recovered;
        sum.reduce_only_orders += r.reduce_only_orders;
        sum.restricted_steps += r.restricted_steps;
        sum.dropped += r.dropped;
        sum.late_snapshots += r.late_snapshots;
    }
    // 确认真的走到了那些分支，不是空转
    EXPECT_GT(sum.orders, 1'000);
    EXPECT_GT(sum.reduce_only_orders, 50);
    EXPECT_GT(sum.restarts, 50);
    EXPECT_GT(sum.recovered, sum.restarts);
    EXPECT_GT(sum.restricted_steps, 10'000);
    EXPECT_GT(sum.dropped, 30);
    EXPECT_GT(sum.late_snapshots, 50);
}

TEST(Random, SameInputGivesTheSameOutput) {
    for (std::uint64_t seed = 100; seed < 103; ++seed) {
        auto a = play(seed, 20, true), b = play(seed, 20, true);
        EXPECT_FALSE(a.log.empty());
        EXPECT_EQ(a.log, b.log);
    }
}

// 5% 的成交回报丢掉：要么之后靠重启恢复对齐，要么停机或只许减仓，不能带着错的持仓照常交易。
TEST(Random, LostFillsAreAlwaysCaught) {
    int diffs = 0, lost = 0;
    for (std::uint64_t seed = 200; seed < 220; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        auto r = play(seed, 20, true);
        EXPECT_EQ(r.unnoticed, 0);
        diffs += r.diffs;
        lost += r.lost;
    }
    EXPECT_GT(lost, 20);
    EXPECT_GT(diffs, 10);
}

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
    std::int64_t snapshot_id = 0;

    explicit Rig(AccountConfig a = account(7, 3)) : desk({std::move(a)}) {}

    AccountRuntime& rt() { return *desk.accounts()[0]; }
    std::int64_t position(std::uint32_t id = 1) { return rt().oms().position(id); }
    CircuitState state() { return rt().oms().state(); }
    std::vector<GatewayCmd> take(std::optional<CmdKind> only = {}) {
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
    void snapshot(std::vector<std::pair<std::uint32_t, std::int64_t>> positions,
                  Money equity = 10'000 * kUsd, std::int64_t liq = 0, Money maint = 0) {
        ++snapshot_id;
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

TEST(Recovery, IncompleteOrAmbiguousSnapshotsAreNotAdopted) {
    Rig r;
    r.desk.start(r.now, r.out);
    r.tick(2 * kSec);
    r.desk.on(AccountState{.recv_ts = r.now, .snapshot_id = 90, .account_id = 3, .n_positions = 2},
              r.out);
    r.desk.on(PositionState{.recv_ts = r.now,
                            .snapshot_id = 90,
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
    r.report(o, OrderStatus::PartiallyFilled, 60);
    r.report(o, OrderStatus::Filled, 40);
    // 快照是在成交之前要的，到得比成交晚：这一次也不能比
    r.snapshot({{1, 60}});
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 5u);
    r.tick(30 * kSec);
    r.now += 1;
    r.snapshot({{1, 100}});
    EXPECT_EQ(r.rt().counters().reconcile_skipped_in_a_row, 0u);
    EXPECT_EQ(r.state(), CircuitState::Active);
}

TEST(Reconcile, APositionInAnInstrumentWeDoNotTradeCountsAtOnce) {
    Rig r;
    r.boot();
    r.snapshot({{9, 0}}); // 有这一条但数量是 0：没事
    EXPECT_NE(r.state(), CircuitState::Halted);
    r.snapshot({{9, -2}});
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
    EXPECT_EQ(r.count(CmdKind::Snapshot), 1u);
    EXPECT_EQ(r.position(), 0);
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

TEST(Live, LiquidationDistanceAndMarginRatio) {
    Rig r;
    r.boot({{1, -100}});
    r.target(-0.5);
    r.snapshot({{1, -100}}, 10'000 * kUsd, 530'000); // 空头，强平价在上方 6%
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
    m.snapshot({{1, 100}}, 10'000 * kUsd, 0, 5'000 * kUsd);
    EXPECT_EQ(m.state(), CircuitState::ReduceOnly);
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
        r.tick(kMs);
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
    auto venue = [&](MdStatus::State s) {
        r.desk.on(MdStatus{.recv_ts = r.now, .venue = Venue::BinanceUm, .state = s}, r.out);
    };
    venue(MdStatus::State::Unavailable);
    EXPECT_EQ(r.state(), CircuitState::Unavailable);
    r.target(-0.5); // 新目标要撤单重下，但现在发什么都没用
    for (int i = 0; i < 60; ++i)
        r.tick(kSec);
    auto during = r.take();
    EXPECT_TRUE(std::all_of(during.begin(), during.end(),
                            [](const GatewayCmd& c) { return c.kind == CmdKind::Snapshot; }));
    r.now += kMs;
    venue(MdStatus::State::Ok);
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
        d.on(
            AccountState{
                .recv_ts = now, .snapshot_id = 1, .account_id = id, .equity = 10'000 * kUsd},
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

// ---- 随机事件序列 ----

namespace {

// 假场所：命令、回报、快照各有随机延迟。回报按顺序到（和网关的约定一样），
// 快照走另一条路，可能比更早的成交回报先到，也可能晚到。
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
    int lost = 0;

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
        auto& book = orders[c.account_id];
        switch (c.kind) {
        case CmdKind::New: {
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
            } // 已经结束的：最终回报还在路上，这里不重复发
            break;
        case CmdKind::Snapshot: {
            std::vector<Msg> batch;
            AccountState a{.exch_ts = now,
                           .recv_ts = 0,
                           .snapshot_id = ++snapshot_id_,
                           .account_id = c.account_id,
                           .n_positions = 0,
                           .wallet = 10'000 * kUsd,
                           .equity = 10'000 * kUsd};
            for (auto [id, qty] : position[c.account_id])
                if (qty != 0) {
                    ++a.n_positions;
                    batch.push_back(PositionState{.recv_ts = 0,
                                                  .snapshot_id = snapshot_id_,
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
    std::int64_t snapshot_id_ = 0;
    std::map<std::uint32_t, std::int64_t> cmd_clock_, report_clock_;
    std::map<std::pair<std::int64_t, std::uint64_t>, GatewayCmd> inbox_;
    std::map<std::pair<std::int64_t, std::uint64_t>, std::vector<Msg>> outbox_;
};

struct Outcome {
    std::string log; // 全部命令和熔断事件，用来比两次运行
    int orders = 0, restarts = 0, recovered = 0, reduce_only_orders = 0, restricted_steps = 0;
    int false_alarms = 0, diffs = 0, lost = 0;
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

    auto feed = [&](const Msg& m) {
        std::map<std::uint32_t, std::pair<CircuitState, Phase>> before;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::int64_t> pos;
        for (const auto& a : desk->accounts()) {
            std::uint32_t id = a->config().oms.account_id;
            before[id] = {a->oms().state(), a->phase()};
            for (const auto& i : a->config().instruments)
                pos[{id, i.id}] = a->oms().position(i.id);
        }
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
            for (const auto& c : out) {
                if (c.account_id != id || c.kind != CmdKind::New)
                    continue;
                ++res.orders;
                EXPECT_TRUE(ids.insert(c.order.cl_id).second) << "撞号";
                EXPECT_TRUE(may_send) << "停机或场所不可用时发了新单";
                may_add[c.order.cl_id] = may_grow;
                if (!may_grow) {
                    ++res.reduce_only_orders;
                    std::int64_t p = a->oms().position(c.order.instrument_id);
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
                }
                continue;
            }
            for (const auto& i : a->config().instruments) {
                std::int64_t p0 = pos[{id, i.id}], p1 = a->oms().position(i.id);
                if (std::abs(p1) > std::abs(p0) || (p0 != 0 && (p0 > 0) != (p1 > 0) && p1 != 0)) {
                    const auto* e = std::get_if<Exec>(&m);
                    ASSERT_TRUE(e);
                    EXPECT_TRUE(may_add[e->report.cl_id]) << "只减仓时发的单把仓位变大了";
                }
            }
        }
        for (const auto& c : out) {
            res.log += std::to_string(c.sent_ns) + "," + std::to_string(static_cast<int>(c.kind)) +
                       "," + std::to_string(c.account_id) + "," + std::to_string(c.order.cl_id) +
                       "," + std::to_string(c.order.price) + "," + std::to_string(c.order.qty) +
                       "\n";
            venue.send(c, now);
        }
        for (const auto& e : desk->circuits().take_events()) {
            res.log += std::to_string(e.ts_ns) + " " + describe(e) + "\n";
            res.diffs += e.cause.reason == Reason::ReconcileDiff;
        }
    };
    auto restart = [&](std::uint32_t boot) {
        // 进程崩溃：本地状态全丢，路上的回报和交易所的挂单都还在
        desk = std::make_unique<Desk>(configs(boot));
        out.clear();
        desk->start(now, out);
        for (const auto& c : out)
            venue.send(c, now);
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
        if (!calm && rand(150) == 0)
            feed(MdStatus{.recv_ts = now,
                          .venue = rand(2) ? Venue::BinanceUm : Venue::Hyperliquid,
                          .instrument_id = 0,
                          .state = static_cast<MdStatus::State>(rand(3))});
        if (now == end || now % (30 * kSec) == 0) // 坏掉的场所过一会儿会好
            for (Venue v : {Venue::BinanceUm, Venue::Hyperliquid})
                feed(MdStatus{
                    .recv_ts = now, .venue = v, .instrument_id = 0, .state = MdStatus::State::Ok});
        if (!calm && rand(600) == 0)
            feed(StrategyStatus{.ts = now,
                                .strategy_id = 1 + static_cast<std::uint32_t>(rand(3)),
                                .state = static_cast<StrategyStatus::State>(rand(2))});
        if (!calm && rand(1'500) == 0) {
            ++res.restarts;
            restart(++boot);
        }
        feed(Tick{now});
    }
    res.lost = venue.lost;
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
    }
    // 确认真的走到了那些分支，不是空转
    EXPECT_GT(sum.orders, 1'000);
    EXPECT_GT(sum.reduce_only_orders, 50);
    EXPECT_GT(sum.restarts, 50);
    EXPECT_GT(sum.recovered, sum.restarts);
    EXPECT_GT(sum.restricted_steps, 10'000);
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

// 核心（真的 libs/oms）怎么对待这个网关特有的几种回答。讲解里写的时间和结果就是从这里来的。

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "fake_chain.hpp"
#include "quant/oms/oms.hpp"

using namespace quant;
using core::OrderStatus;
using core::RejectReason;
using oms::Command;
using oms::State;

namespace {

constexpr std::int64_t kSec = 1'000'000'000;
constexpr std::uint32_t kId = 3;

struct Core {
    core::Instrument info = venues::uniswap_v3::test::weth_usdc();
    oms::Oms oms{{&info, 1}, config()};
    std::vector<Command> out;
    core::OrderRequest order;

    static oms::Config config() {
        oms::Config c;
        c.start_sec = 1;
        c.venue = core::Venue::UniswapV3Arb;
        c.capital = 1'000 * core::kMoneyOne;
        c.clamp_to_reduce = true;
        c.limits.instruments[kId] = {.max_order_notional = 10'000 * core::kMoneyOne,
                                     .max_order_qty = 1'000'000,
                                     .max_position_notional = 10'000 * core::kMoneyOne};
        c.limits.price_band = 2'000'000;
        c.limits.strategy_max_gross = c.limits.account_max_gross = 10'000 * core::kMoneyOne;
        c.limits.max_leverage_bp = 20'000;
        c.limits.strategy_orders_per_window = c.limits.venue_orders_per_window = 100;
        c.limits.stale_after_ns = 600 * kSec;
        c.limits.max_consecutive_rejects = 10;
        return c;
    }
    // 下一张买单，并且报过 New。
    Core() {
        oms.on_market(kId, 15'000'000, 15'000'000, 15'000'000, 0);
        oms.on_equity(1'000 * core::kMoneyOne);
        oms.on_target(kId, 0.5, 0, out);
        order = out.at(0).order;
        out.clear();
        report(OrderStatus::New, 0);
    }
    void report(OrderStatus status, std::int64_t now, RejectReason reason = RejectReason::None) {
        core::ExecReport r;
        r.cl_id = order.cl_id;
        r.instrument_id = kId;
        r.side = order.side;
        r.status = status;
        r.reason = reason;
        if (status == OrderStatus::Filled) {
            r.fill_qty = order.qty;
            r.fill_price = 15'000'000;
        }
        oms.on_report(r, now, out);
    }
    // 一直走到核心又发出一条命令，返回它和时间（秒）。
    std::pair<Command::Kind, std::int64_t> next_command(std::int64_t from_s) {
        for (std::int64_t s = from_s + 1; s < from_s + 100; ++s) {
            oms.on_timer(s * kSec, out);
            if (!out.empty())
                return {std::exchange(out, {}).at(0).kind, s};
        }
        ADD_FAILURE() << "没有动静";
        return {};
    }
};

} // namespace

// 报过 New 的单，nonce 却被别的交易占走：核心当场不认 NotFound，但撤单和查单都得到同样的说法之后，
// 会自己结束它，并且把整个场所切到只许减仓。
TEST(CoreContract, NotFoundAfterNewIsSettledByTheNextQuery) {
    Core c;
    c.oms.on_not_found(c.order.cl_id, kSec, c.out);
    EXPECT_EQ(c.oms.live_order_state(kId), State::New);
    EXPECT_EQ(c.oms.state(), risk::CircuitState::Active);

    EXPECT_EQ(c.next_command(1), std::pair(Command::Kind::Cancel, std::int64_t{20}));
    c.report(OrderStatus::Rejected, 20 * kSec, RejectReason::UnknownOrder);
    EXPECT_EQ(c.next_command(20), std::pair(Command::Kind::Query, std::int64_t{25}));
    c.oms.on_not_found(c.order.cl_id, 25 * kSec, c.out);
    EXPECT_EQ(c.oms.live_order_state(kId), std::nullopt);
    EXPECT_EQ(c.oms.state(), risk::CircuitState::ReduceOnly);
    EXPECT_TRUE(c.out.empty());
}

// 在途的单撤不回来：核心来撤、来查，我们答 UnknownOrder、New，最后上链的成交照样认。
TEST(CoreContract, FillAfterRefusedCancelIsAccepted) {
    Core c;
    EXPECT_EQ(c.next_command(0), std::pair(Command::Kind::Cancel, std::int64_t{20}));
    c.report(OrderStatus::Rejected, 20 * kSec, RejectReason::UnknownOrder);
    EXPECT_EQ(c.next_command(20), std::pair(Command::Kind::Query, std::int64_t{25}));
    c.report(OrderStatus::New, 25 * kSec);
    c.report(OrderStatus::Filled, 26 * kSec);
    EXPECT_EQ(c.oms.live_order_state(kId), std::nullopt);
    EXPECT_EQ(c.oms.position(kId), c.order.qty);
    EXPECT_EQ(c.oms.state(), risk::CircuitState::Active);
}

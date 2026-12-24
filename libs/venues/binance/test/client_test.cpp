#include "quant/venues/binance/client.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fake_exchange.hpp"

using namespace quant;
using namespace quant::venues::binance;
using namespace std::chrono_literals;
using core::OrderKind;
using core::Side;
using nlohmann::json;
using test::btc;
using test::error;
using test::eth;
using test::Reply;
using test::Req;

namespace {

// 客户端和假交易所跑在同一个线程上。
class BinanceClient : public net::test::NetTest {
protected:
    test::FakeExchange ex{io};
    std::unique_ptr<Client> c;

    void open(Channel channel = Channel::Rest) {
        c = std::make_unique<Client>(
            io, tls,
            ClientConfig{.rest = ex.endpoint(),
                         .ws_api = ex.endpoint(),
                         .channel = channel,
                         .instruments = {btc(), eth()},
                         .accounts = {{ex.users[0].key, ex.users[0].secret},
                                      {ex.users[1].key, ex.users[1].secret}}});
    }
    static core::OrderRequest order(std::uint64_t id, OrderKind kind = OrderKind::PostOnly) {
        return {.cl_id = id,
                .instrument_id = 1,
                .side = Side::Buy,
                .kind = kind,
                .price = 4'500'010,
                .qty = 20};
    }
    // 发一个请求，跑到有结果为止。
    template <class T, class F> Result<T> wait(F f) {
        std::optional<Result<T>> got;
        f([&](Result<T> r) { got = std::move(r); });
        EXPECT_TRUE(run_until([&] { return got.has_value(); }));
        return got.value_or(Result<T>{});
    }
};

} // namespace

TEST_F(BinanceClient, PlaceSendsExactFields) {
    open();
    auto r = wait<OrderInfo>([&](auto cb) { c->place(0, order(7), cb); });
    EXPECT_EQ(r.outcome, Outcome::Ok);
    EXPECT_EQ(r.value.cl_id, 7u);
    EXPECT_EQ(r.value.state, OrderInfo::State::Open);
    Req req = ex.log.back();
    EXPECT_EQ(req.method + " " + req.path, "POST /fapi/v1/order");
    EXPECT_EQ(req.get("symbol"), "BTCUSDT");
    EXPECT_EQ(req.get("side"), "BUY");
    EXPECT_EQ(req.get("type"), "LIMIT");
    EXPECT_EQ(req.get("timeInForce"), "GTX");
    EXPECT_EQ(req.get("price"), "45000.1"); // 不带多余的 0
    EXPECT_EQ(req.get("quantity"), "0.02");
    EXPECT_EQ(req.get("newClientOrderId"), "q7");
    EXPECT_EQ(req.get("reduceOnly"), "");

    core::OrderRequest close = order(8, OrderKind::Ioc);
    close.side = Side::Sell;
    close.reduce_only = true;
    r = wait<OrderInfo>([&](auto cb) { c->place(0, close, cb); });
    EXPECT_EQ(r.value.state, OrderInfo::State::Filled);
    EXPECT_EQ(r.value.executed, 20);
    req = ex.log.back();
    EXPECT_EQ(req.get("side"), "SELL");
    EXPECT_EQ(req.get("timeInForce"), "IOC");
    EXPECT_EQ(req.get("reduceOnly"), "true");
    EXPECT_THROW(c->place(0, {.cl_id = 9, .instrument_id = 99}, [](auto) {}),
                 std::invalid_argument);
}

// risk-guard 的用法：查持仓 → 撤全部挂单 → 按标记价加保护平掉。
TEST_F(BinanceClient, RiskGuardFlattens) {
    open();
    ex.users[0].positions = {{{"symbol", "BTCUSDT"},
                              {"positionSide", "BOTH"},
                              {"positionAmt", "-0.020"},
                              {"entryPrice", "45000.0"},
                              {"markPrice", "45100.04"},
                              {"liquidationPrice", "90000"},
                              {"notional", "-902.0008"}}};
    (void)wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); });
    const auto snap = wait<Snapshot>([&](auto cb) { c->snapshot(0, cb); });
    ASSERT_EQ(snap.outcome, Outcome::Ok);
    EXPECT_EQ(snap.value.account.equity, 1010 * core::kMoneyOne + core::kMoneyOne / 2);
    ASSERT_EQ(snap.value.positions.size(), 1u);
    const Position& p = snap.value.positions[0];
    EXPECT_EQ(wait<None>([&](auto cb) { c->cancel_all(0, p.symbol, cb); }).outcome, Outcome::Ok);
    EXPECT_TRUE(
        wait<std::vector<OrderInfo>>([&](auto cb) { c->open_orders(0, cb); }).value.empty());
    core::OrderRequest flat = order(2, OrderKind::Ioc);
    flat.price = (p.mark + p.mark / 100) / btc().tick * btc().tick;
    flat.qty = -p.position;
    flat.reduce_only = true;
    const auto r = wait<OrderInfo>([&](auto cb) { c->place(0, flat, cb); });
    EXPECT_EQ(r.value.state, OrderInfo::State::Filled);
    EXPECT_EQ(ex.find("q2").price, 4'555'100);
}

TEST_F(BinanceClient, OutcomesAreClassified) {
    open();
    const auto place = [&](std::uint64_t id) {
        return wait<OrderInfo>([&](auto cb) { c->place(0, order(id), cb); });
    };
    std::optional<Reply> next;
    ex.before = [&](const Req& r) {
        return r.path == "/fapi/v1/order" ? std::exchange(next, std::nullopt) : std::nullopt;
    };
    next = error(400, -2019, "Margin is insufficient.");
    auto r = place(1);
    EXPECT_EQ(r.outcome, Outcome::Rejected);
    EXPECT_EQ(r.code, -2019);
    for (const Reply& unclear :
         {error(503, 0), error(500, -1000), error(408, -1007), error(400, -1000), error(400, -1001),
          error(400, -1006), error(400, -1007), error(400, -4116), Reply{.drop = true},
          Reply{.body = "<html>"}}) {
        next = unclear;
        r = place(2);
        EXPECT_EQ(r.outcome, Outcome::Unknown) << unclear.status << unclear.body;
    }
    EXPECT_TRUE(ex.orders.empty()); // 一次都没有自动重发
    EXPECT_EQ(ex.placed(), 11);
}

TEST_F(BinanceClient, ClockSkewIsCorrected) {
    ex.skew_ns = 40'000'000'000;
    open();
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    EXPECT_NEAR(static_cast<double>(c->server_now_ns() - core::utc_now_ns()), 40e9, 1e9);
    // 运行中时钟又跳了：被 -1021 挡回来，对完时自动再发一次，只成一张单
    ex.skew_ns = -40'000'000'000;
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(2), cb); }).outcome, Outcome::Ok);
    EXPECT_EQ(ex.placed(), 3);
    EXPECT_EQ(ex.orders.size(), 2u);
}

// 被限频之后，撤单排在早就在等的下单前面。用 WebSocket API 测：都在一条连接上，先后是确定的。
TEST_F(BinanceClient, CancelJumpsTheQueueAfterRateLimit) {
    open(Channel::WsApi);
    (void)wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); });
    bool limited = false;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (!r.ws || std::exchange(limited, true))
            return std::nullopt;
        const json data{{"retryAfter", ex.now_ms() + 100}};
        return Reply{
            .status = 429,
            .body = json{{"code", -1003}, {"msg", "Too many requests"}, {"data", data}}.dump()};
    };
    int done = 0;
    const auto cb = [&](Result<OrderInfo> r) {
        EXPECT_EQ(r.outcome, Outcome::Ok);
        ++done;
    };
    ex.log.clear();
    c->place(0, order(2), cb);
    ASSERT_TRUE(run_until([&] { return c->stats().limited == 1; }));
    core::OrderRequest reduce = order(4);
    reduce.reduce_only = true;
    c->place(0, order(3), cb);
    c->place(0, reduce, cb);
    c->cancel(0, 1, 1, cb);
    ASSERT_TRUE(run_until([&] { return done == 4; }));
    std::vector<std::string> sent;
    for (const Req& r : ex.log)
        if (r.ws)
            sent.push_back(r.get("newClientOrderId") + r.get("origClientOrderId"));
    EXPECT_EQ(sent, (std::vector<std::string>{"q2", "q1", "q4", "q2", "q3"}));
}

// 一个账户的下单次数用完了：撤单和别的账户照常，排队的单可以拿掉。
TEST_F(BinanceClient, OrderCountIsPerAccount) {
    open();
    ex.after = [&](const Req& r) -> std::optional<Reply> {
        if (r.method != "POST" || r.path != "/fapi/v1/order" || r.account != 0)
            return std::nullopt;
        return Reply{
            .body = R"({"symbol":"BTCUSDT","clientOrderId":"q1","orderId":9000,)"
                    R"("side":"BUY","status":"NEW","price":"1","origQty":"1",)"
                    R"("executedQty":"0","updateTime":1})",
            .headers = {{"X-MBX-ORDER-COUNT-10S", "300"}, {"X-MBX-ORDER-COUNT-1M", "300"}}};
    };
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    bool leaked = false;
    c->place(0, order(2), [&](auto) { leaked = true; });
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->cancel(0, 1, 1, cb); }).outcome, Outcome::Ok);
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(1, order(3), cb); }).outcome, Outcome::Ok);
    EXPECT_TRUE(c->withdraw(0, 2));
    EXPECT_FALSE(c->withdraw(0, 2));
    EXPECT_FALSE(leaked);
    EXPECT_EQ(ex.placed(), 2);
}

// WebSocket API 把已用次数放在应答的 rateLimits 里，作用和 REST 的头一样。
TEST_F(BinanceClient, WebSocketApiUsesReportedLimits) {
    open(Channel::WsApi);
    const auto used = [](const char* type, int limit, int count) {
        return json{{"rateLimitType", type},
                    {"interval", "MINUTE"},
                    {"intervalNum", 1},
                    {"limit", limit},
                    {"count", count}};
    };
    ex.ws_limits = json::array({used("ORDERS", 1200, 1200)});
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    ex.ws_limits = json::array({used("REQUEST_WEIGHT", 2400, 2400)});
    c->place(0, order(2), [](auto) {});
    // 只管这个账户的下单
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(1, order(3), cb); }).outcome, Outcome::Ok);
    EXPECT_TRUE(c->withdraw(0, 2));
    // 上一个应答说权重也用完了：撤单要 1 权重，得等
    bool canceled = false;
    c->cancel(0, 1, 1, [&](auto) { canceled = true; });
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->query(0, 1, 1, cb); }).outcome, Outcome::Ok);
    EXPECT_FALSE(canceled);
}

// 418 和 429 一样：对方没有执行，留在队里，解封之后再发；这期间算不通。
TEST_F(BinanceClient, BanBlocksThenResumes) {
    open();
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    ASSERT_TRUE(c->healthy());
    bool banned = false;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.path != "/fapi/v1/order" || std::exchange(banned, true))
            return std::nullopt;
        return Reply{.status = 418,
                     .body = R"({"code":-1003,"msg":"banned"})",
                     .headers = {{"Retry-After", "1"}}};
    };
    std::optional<Result<OrderInfo>> got;
    c->cancel(0, 1, 1, [&](auto r) { got = std::move(r); });
    ASSERT_TRUE(run_until([&] { return c->stats().limited == 1; }));
    EXPECT_FALSE(c->healthy());
    EXPECT_FALSE(got);
    ASSERT_TRUE(run_until([&] { return got && c->healthy(); }));
    EXPECT_EQ(got->outcome, Outcome::Ok);
}

// 封禁之前发出去的对时，封禁之后才回来：它成功了也不能算恢复。
TEST_F(BinanceClient, LateClockAnswerDoesNotEndTheBan) {
    open();
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    ex.latency = [](const Req& r) { return r.path == "/fapi/v1/time" ? 200ms : 0ms; };
    Reply next = error(503, 0);
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        return r.path == "/fapi/v1/order" ? std::optional(next) : std::nullopt;
    };
    ex.skew_ns = 5'000'000'000; // 靠这个看出对时的应答到了
    const int probes = ex.count("GET", "/fapi/v1/time");
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->query(0, 1, 1, cb); }).outcome, Outcome::Unknown);
    ASSERT_TRUE(run_until([&] { return ex.count("GET", "/fapi/v1/time") == probes + 1; }));
    next = {.status = 418, .headers = {{"Retry-After", "600"}}};
    c->cancel(0, 1, 1, [](auto) {});
    ASSERT_TRUE(run_until([&] { return c->stats().limited == 1; }));
    EXPECT_LT(c->server_now_ns() - core::utc_now_ns(), 2'500'000'000);
    ASSERT_TRUE(run_until([&] { return c->server_now_ns() - core::utc_now_ns() > 2'500'000'000; }));
    EXPECT_FALSE(c->healthy());
}

// 一个接口回 503、对时是好的：不算整个不可用。对时也不行才算。
TEST_F(BinanceClient, ServerErrorsAreProbed) {
    open();
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    bool all = false;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (all || r.path == "/fapi/v1/order")
            return error(503, 0);
        return std::nullopt;
    };
    const auto query = [&] { return wait<OrderInfo>([&](auto cb) { c->query(0, 1, 1, cb); }); };
    const int probes = ex.count("GET", "/fapi/v1/time");
    EXPECT_EQ(query().outcome, Outcome::Unknown);
    ASSERT_TRUE(run_until([&] { return ex.count("GET", "/fapi/v1/time") == probes + 1; }));
    EXPECT_EQ(query().outcome, Outcome::Unknown);
    EXPECT_TRUE(c->healthy());
    all = true;
    EXPECT_EQ(query().outcome, Outcome::Unknown);
    ASSERT_TRUE(run_until([&] { return !c->healthy(); }));
    ex.before = nullptr;
    ASSERT_TRUE(run_until([&] { return c->healthy(); }));
}

// 资金费率有单独的限额（5 分钟 500 次）。用满了会被 429 封掉全部请求，所以自己先停。
TEST_F(BinanceClient, FundingHistoryHasItsOwnBudget) {
    open();
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome, Outcome::Ok);
    for (int i = 0; i < 300; ++i)
        c->funding_rates(1, 0, [](auto) {});
    const auto sent = [&] { return ex.count("GET", "/fapi/v1/fundingRate"); };
    ASSERT_TRUE(run_until([&] { return sent() >= 200; }));
    // 别的公开行情请求和它走同一条连接，照样能过
    const auto bars = wait<std::vector<core::Kline>>(
        [&](auto cb) { c->klines(1, 100 * test::kMin, 101 * test::kMin, cb); });
    EXPECT_EQ(bars.outcome, Outcome::Ok);
    EXPECT_LT(sent(), 210);
}

// 权重用完了：补行情先停，下单（权重 0）和撤单不受影响。
TEST_F(BinanceClient, UsedWeightHeaderHoldsBackfill) {
    open();
    ex.after = [&](const Req& r) -> std::optional<Reply> {
        if (r.path != "/fapi/v3/positionRisk")
            return std::nullopt;
        return Reply{.body = "[]", .headers = {{"X-MBX-USED-WEIGHT-1M", "2150"}}};
    };
    (void)wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); });
    c->snapshot(0, [](auto) {});
    ASSERT_TRUE(run_until([&] { return ex.count("GET", "/fapi/v3/positionRisk") == 1; }));
    ASSERT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(2), cb); }).outcome, Outcome::Ok);
    bool got = false;
    const std::int64_t from = 100 * test::kMin;
    c->klines(1, from, from + test::kMin, [&](auto) { got = true; });
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->cancel(0, 1, 1, cb); }).outcome, Outcome::Ok);
    EXPECT_FALSE(got);
    EXPECT_EQ(ex.count("GET", "/fapi/v1/klines"), 0);
}

TEST_F(BinanceClient, WebSocketApiTimesOutAndReconnects) {
    open(Channel::WsApi);
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.get("newClientOrderId") == "q1")
            return Reply{.drop = true};
        if (r.get("newClientOrderId") == "q2")
            return Reply{.hold = true};
        return std::nullopt;
    };
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(1), cb); }).outcome,
              Outcome::Unknown);
    EXPECT_EQ(c->stats().ws_api_reconnects, 1u);
    EXPECT_FALSE(c->healthy());
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->place(0, order(2), cb); }).outcome,
              Outcome::Unknown); // 5 秒没回音
    const auto r = wait<OrderInfo>([&](auto cb) { c->place(1, order(3), cb); });
    EXPECT_EQ(r.outcome, Outcome::Ok); // 两个账户共用一条连接，各签各的名
    EXPECT_EQ(ex.log.back().key, ex.users[1].key);
    EXPECT_TRUE(ex.log.back().ws);
}

TEST_F(BinanceClient, SettingsAndErrors) {
    open();
    ex.users[0].margin = "ISOLATED";
    const auto s = wait<Settings>([&](auto cb) { c->settings(0, cb); });
    ASSERT_EQ(s.outcome, Outcome::Ok);
    EXPECT_TRUE(s.value.can_trade);
    EXPECT_FALSE(s.value.hedge_mode);
    EXPECT_FALSE(s.value.fee_burn);
    EXPECT_TRUE(s.value.symbols.at("ETHUSDT").isolated);
    EXPECT_EQ(s.value.symbols.at("ETHUSDT").leverage, 5);

    const auto r = wait<OrderInfo>([&](auto cb) { c->query(0, 1, 5, cb); });
    EXPECT_EQ(r.outcome, Outcome::Rejected);
    EXPECT_EQ(r.code, kNoSuchOrder);
    EXPECT_EQ(wait<OrderInfo>([&](auto cb) { c->cancel(0, 1, 5, cb); }).code, kUnknownOrder);
}

TEST_F(BinanceClient, BadConfigThrows) {
    const auto make = [&](ClientConfig cfg) { Client(io, tls, std::move(cfg)); };
    core::Instrument other = btc();
    other.venue = "hyperliquid";
    EXPECT_THROW(make({.instruments = {other}}), std::invalid_argument);
    other = btc();
    other.symbol = "BTCUSDC";
    EXPECT_THROW(make({.instruments = {other}}), std::invalid_argument);
    EXPECT_THROW(make({.instruments = {btc(), btc()}}), std::invalid_argument);
    EXPECT_THROW(make({.instruments = {btc()}, .accounts = {{"", "x"}}}), std::invalid_argument);
    try {
        make({.instruments = {btc()}, .accounts = {{"key", "hidden\n"}}});
        FAIL();
    } catch (const std::invalid_argument& e) {
        EXPECT_EQ(std::string(e.what()).find("hidden"), std::string::npos);
    }
}

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>

#include "fake_exchange.hpp"
#include "order_rtt.hpp"

namespace quant::mdbench {
namespace {

using namespace std::chrono_literals;
using venues::binance::test::FakeExchange;
using venues::binance::test::Reply;
using venues::binance::test::Req;

class OrderRttTest : public net::test::NetTest {
protected:
    void SetUp() override {
        config.rest = config.ws_api = exchange.endpoint();
        config.credentials = {.api_key = exchange.users[0].key, .secret = exchange.users[0].secret};
        config.rounds = 5;
        config.warmup = 2;
        config.gap = 0ms;
        config.settle = 0ms;
        exchange.before = [this](const Req& r) { return answer(r); };
    }
    std::optional<Reply> answer(const Req& r) {
        if (r.path == "/fapi/v1/exchangeInfo")
            return Reply{
                .body =
                    R"({"symbols":[{"symbol":"BTCUSDT","contractType":"PERPETUAL","status":"TRADING","pricePrecision":2,"quantityPrecision":3,"filters":[{"filterType":"PRICE_FILTER","tickSize":"0.10"},{"filterType":"LOT_SIZE","stepSize":"0.001"},{"filterType":"MIN_NOTIONAL","notional":"50"}]}]})"};
        return more ? more(r) : std::nullopt;
    }
    // 跑完返回结果，抛异常就记在 error 里。
    OrderRttReport run() {
        OrderRttReport out;
        bool done = false;
        error.clear();
        boost::asio::co_spawn(io, run_order_rtt(io, tls, config),
                              [&](std::exception_ptr e, OrderRttReport r) {
                                  done = true;
                                  out = std::move(r);
                                  try {
                                      if (e)
                                          std::rethrow_exception(e);
                                  } catch (const std::exception& x) {
                                      error = x.what();
                                  }
                              });
        EXPECT_TRUE(run_until([&] { return done; }));
        return out;
    }
    int open_orders() const {
        int n = 0;
        for (const auto& o : exchange.orders)
            n += o.open();
        return n;
    }

    FakeExchange exchange{io};
    OrderRttConfig config;
    std::function<std::optional<Reply>(const Req&)> more;
    std::string error;
};

TEST_F(OrderRttTest, MeasuresBothChannelsAndLeavesNothingBehind) {
    exchange.latency = [](const Req& r) { // 只有 REST 的应答慢，结果里要看得出来
        return r.path == "/fapi/v1/order" ? 20ms : 0ms;
    };
    const OrderRttReport r = run();
    ASSERT_EQ(error, "");
    EXPECT_EQ(r.rest.place.size(), 5u); // 预热的两对不算
    EXPECT_EQ(r.rest.cancel.size(), 5u);
    EXPECT_EQ(r.ws_api.place.size(), 5u);
    EXPECT_EQ(r.ws_api.cancel.size(), 5u);
    EXPECT_EQ(r.rest.failed + r.ws_api.failed, 0);
    EXPECT_GE(quantile(r.rest.place, 0.0), 20'000'000);
    EXPECT_GE(quantile(r.rest.cancel, 0.0), 20'000'000);
    EXPECT_LT(quantile(r.ws_api.place, 0.5), 20'000'000);

    ASSERT_EQ(exchange.orders.size(), 14u);
    EXPECT_EQ(open_orders(), 0);
    int ws = 0;
    std::vector<bool> order_of_channels;
    for (const Req& q : exchange.log)
        if (q.path == "/fapi/v1/order" && q.method == "POST") {
            ws += q.ws;
            order_of_channels.push_back(q.ws);
            EXPECT_EQ(q.get("side"), "BUY");
            EXPECT_EQ(q.get("timeInForce"), "GTX");
        }
    EXPECT_EQ(ws, 7);
    // 每一对里两条通道各一次，谁先谁后不固定
    bool ws_first = false, rest_first = false;
    for (std::size_t i = 0; i < order_of_channels.size(); i += 2) {
        EXPECT_NE(order_of_channels[i], order_of_channels[i + 1]);
        (order_of_channels[i] ? ws_first : rest_first) = true;
    }
    EXPECT_TRUE(ws_first && rest_first);
    for (const auto& o : exchange.orders) {
        // 假交易所的价格在 1000 到 1100 之间，八成之后离最低价还差得远
        EXPECT_LT(o.price, 90'000);
        EXPECT_GT(o.price * o.qty, 50 * 100'000); // 过了最小名义价值
        EXPECT_LT(o.price * o.qty, 52 * 100'000); // 但没多多少
    }
}

TEST_F(OrderRttTest, RefusesAnythingButTheTestnet) {
    for (const char* host : {"fapi.binance.com", "ws-fapi.binance.com", "api.binance.com",
                             "demo-fapi.binance.com.example.com", ""}) {
        config.rest = {.host = host};
        config.ws_api = exchange.endpoint();
        run();
        EXPECT_NE(error.find("只许连币安测试网"), std::string::npos) << host;
        config.rest = exchange.endpoint();
        config.ws_api = {.host = host};
        run();
        EXPECT_NE(error.find("只许连币安测试网"), std::string::npos) << host;
    }
    config.ws_api = {.host = "testnet.binancefuture.com", .tls = false}; // 明文也不行
    run();
    EXPECT_NE(error.find("只许连币安测试网"), std::string::npos);
    EXPECT_TRUE(exchange.log.empty());
    // 默认地址就是测试网
    EXPECT_EQ(OrderRttConfig{}.rest.host, "demo-fapi.binance.com");
    EXPECT_EQ(OrderRttConfig{}.ws_api.host, "testnet.binancefuture.com");
}

TEST_F(OrderRttTest, RefusesToRunNextToExistingOrders) {
    exchange.orders.push_back({.account = 0,
                               .id = 1,
                               .cl_id = "mine",
                               .symbol = "BTCUSDT",
                               .side = "BUY",
                               .tif = "GTC",
                               .reduce_only = "",
                               .price = 100,
                               .qty = 1});
    run();
    EXPECT_NE(error.find("已经有挂单"), std::string::npos) << error;
    EXPECT_EQ(open_orders(), 1); // 没有动它
    EXPECT_EQ(exchange.count("DELETE", "/fapi/v1/allOpenOrders"), 0);
}

TEST_F(OrderRttTest, FailuresAreCountedNotMeasuredAndStillCleanedUp) {
    // 第三次下单被拒；第五次交易所收下了，应答却说不清楚
    int n = 0, cancels = 0;
    more = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/order" && r.method == "POST" && ++n == 3)
            return venues::binance::test::error(400, -2019, "Margin is insufficient.");
        if (r.path == "/fapi/v1/allOpenOrders" && ++cancels == 1)
            return Reply{.body = R"({"code":200,"msg":"done"})"}; // 说撤了，其实没撤
        return std::nullopt;
    };
    int m = 0;
    exchange.after = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/order" && r.method == "POST" && ++m == 5)
            return Reply{.status = 503, .body = R"({"code":-1000,"msg":"unknown"})"};
        return std::nullopt;
    };
    const OrderRttReport r = run();
    ASSERT_EQ(error, "");
    EXPECT_EQ(r.rest.failed + r.ws_api.failed, 2);
    // 5 对共 10 次。被拒的那次在预热里，本来就不算；说不清楚的那次不进样本
    EXPECT_EQ(r.rest.place.size() + r.ws_api.place.size(), 9u);
    EXPECT_FALSE(r.last_error.empty());
    EXPECT_EQ(open_orders(), 0); // 说不清楚的那张也撤了
    EXPECT_EQ(cancels, 2);       // 第一次全撤没撤掉，核对时发现，又撤了一次
}

// 应答说不清楚，单子过一会儿才真的挂上：马上全撤会漏掉它，要等到它不可能再执行了才撤。
TEST_F(OrderRttTest, WaitsOutAnUnclearOrderBeforeTheFinalCancel) {
    // 等的时间比 recvWindow 长，过了对方就不会再执行
    EXPECT_GT(OrderRttConfig{}.settle, venues::binance::kRecvWindow);
    config.rounds = 1;
    config.warmup = 0;
    config.settle = 200ms;
    boost::asio::steady_timer late(io);
    bool landed = false;
    more = [&](const Req& r) -> std::optional<Reply> {
        if (r.path != "/fapi/v1/order" || r.method != "POST" || exchange.placed() != 1)
            return std::nullopt;
        late.expires_after(150ms);
        late.async_wait([&, id = r.get("newClientOrderId")](boost::system::error_code ec) {
            if (ec)
                return;
            landed = true;
            exchange.orders.push_back({.account = 0,
                                       .id = 99,
                                       .cl_id = id,
                                       .symbol = "BTCUSDT",
                                       .side = "BUY",
                                       .tif = "GTX",
                                       .reduce_only = "",
                                       .price = 100,
                                       .qty = 1});
        });
        return Reply{.status = 503, .body = R"({"code":-1000,"msg":"unknown"})"};
    };
    const OrderRttReport r = run();
    ASSERT_EQ(error, "");
    EXPECT_EQ(r.rest.failed + r.ws_api.failed, 1) << r.last_error;
    ASSERT_TRUE(run_until([&] { return landed; }));
    EXPECT_EQ(open_orders(), 0);
}

TEST_F(OrderRttTest, StopsAfterTooManyFailures) {
    more = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/order")
            return venues::binance::test::error(400, -2019, "Margin is insufficient.");
        return std::nullopt;
    };
    config.rounds = 1000;
    run();
    EXPECT_NE(error.find("失败了 10 次"), std::string::npos) << error;
    EXPECT_EQ(exchange.count("POST", "/fapi/v1/order"), 10);
    EXPECT_EQ(exchange.count("DELETE", "/fapi/v1/allOpenOrders"), 1);
}

TEST_F(OrderRttTest, StoppingEarlyStillCleansUp) {
    bool stop = false;
    config.stop = &stop;
    config.rounds = 1000;
    more = [&](const Req& r) -> std::optional<Reply> {
        stop = stop || exchange.placed() > 6;
        (void)r;
        return std::nullopt;
    };
    const OrderRttReport r = run();
    ASSERT_EQ(error, "");
    EXPECT_LT(r.rest.place.size(), 20u);
    EXPECT_EQ(open_orders(), 0);
    EXPECT_EQ(exchange.count("DELETE", "/fapi/v1/allOpenOrders"), 1);
}

TEST(Quantile, IsExact) {
    EXPECT_EQ(quantile({}, 0.5), 0);
    EXPECT_EQ(quantile({7}, 0.99), 7);
    EXPECT_EQ(quantile({4, 1, 3, 2}, 0.5), 2);
    EXPECT_EQ(quantile({4, 1, 3, 2}, 0.75), 3);
    EXPECT_EQ(quantile({4, 1, 3, 2}, 1.0), 4);
    EXPECT_EQ(quantile({4, 1, 3, 2}, 0.0), 1);
}

} // namespace
} // namespace quant::mdbench

// 客户端单独用（独立守护进程就是这么用的）、限频排队、死人开关的续期。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "account.hpp"
#include "fake_exchange.hpp"

using namespace quant;
using namespace quant::venues::hyperliquid;
using namespace quant::venues::hyperliquid::test;
using namespace std::chrono_literals;
using Priority = Throttle::Priority;

namespace {

evm::PrivateKey test_key(int i) {
    return evm::PrivateKey(evm::keccak256("quant-hyperliquid-test-" + std::to_string(i)).be);
}

class HyperliquidClient : public net::test::NetTest {
protected:
    FakeExchange ex{io};
    Throttle throttle{io, 1200};
    Account account{
        .account_id = 1, .api_key = test_key(1), .master = test_key(101).address(), .leverage = 3};
    std::string user = evm::to_hex(account.master.bytes);
    ClientConfig config{.api = ex.server.endpoint(), .mainnet = false};
    Client client{io, tls, config, throttle, &account};

    HyperliquidClient() {
        ex.users[user];
        ex.agents[evm::to_hex(account.api_key.address().bytes)] = user;
    }
    // 发一个请求并等到回答
    template <class T> Result<T> get(const std::function<void(Callback<T>)>& call) {
        std::optional<Result<T>> out;
        call([&](Result<T> r) { out = std::move(r); });
        EXPECT_TRUE(run_until([&] { return out.has_value(); }));
        return out.value_or(Result<T>{});
    }
    Result<Nothing> verify() {
        return get<Nothing>([&](auto cb) { client.verify({"BTC"}, cb); });
    }
};

TEST_F(HyperliquidClient, FlattenClosesEveryPosition) {
    ASSERT_TRUE(verify().ok());
    ex.users[user].positions =
        json::array({position("BTC", "-0.01", "0.0"), position("SOL", "3.5", "0.0")});
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "order")
            ex.users[user].positions.clear();
        return {};
    };
    const auto r = get<std::size_t>([&](auto cb) { client.flatten(100, cb); });
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.value, 0u);
    ASSERT_EQ(ex.count("order"), 1); // 一个请求里带两张单
    const json& orders = ex.actions.back()["orders"];
    ASSERT_EQ(orders.size(), 2u);
    for (const auto& o : orders) {
        EXPECT_EQ(o["r"], true);
        EXPECT_EQ(o["t"]["limit"]["tif"], "Ioc");
    }
    // 多头卖出：买一 46367 让 1% 是 45903.33，5 位有效数字往下取
    EXPECT_EQ(orders[0]["b"], false);
    EXPECT_EQ(orders[0]["p"], "45903");
    EXPECT_EQ(orders[0]["s"], "3.5");
    // 空头买回：卖一 46368 让 1% 是 46831.68，往上取
    EXPECT_EQ(orders[1]["b"], true);
    EXPECT_EQ(orders[1]["p"], "46832");
    EXPECT_EQ(orders[1]["s"], "0.01");
    // 没有持仓时什么都不发
    EXPECT_TRUE(get<std::size_t>([&](auto cb) { client.flatten(100, cb); }).ok());
    EXPECT_EQ(ex.count("order"), 1);
}

TEST_F(HyperliquidClient, CancelAllCoversEveryCoinAndRelists) {
    ASSERT_TRUE(verify().ok());
    auto place = [&](std::uint32_t asset, std::optional<std::uint64_t> id) {
        const auto r = get<ExchangeReply>([&](auto cb) {
            client.place({{.asset = asset, .buy = true, .price = "100", .size = "1", .cl_id = id}},
                         now_ms() + 5'000, cb);
        });
        EXPECT_TRUE(r.ok()) << r.error;
    };
    place(0, 1);
    place(2, std::nullopt); // 不是我们编的号也要撤
    int lists = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        // 第一次列完之后又冒出来一张
        if (q["type"] == "openOrders" && ++lists == 2)
            ex.users[user].orders.push_back(
                {{"order", {{"coin", "ETH"}, {"oid", 5}, {"sz", "1"}, {"origSz", "1"}}},
                 {"status", "open"}});
        return {};
    };
    ASSERT_TRUE(get<Nothing>([&](auto cb) { client.cancel_all(cb); }).ok());
    EXPECT_EQ(lists, 3);
    for (const auto& o : ex.users[user].orders)
        EXPECT_EQ(o["status"], "canceled");
}

TEST_F(HyperliquidClient, OutcomesAreToldApart) {
    ASSERT_TRUE(verify().ok());
    const std::vector<std::pair<FakeExchange::Reply, Status>> cases{
        {{.drop = true}, Status::Unknown},
        {{.status = 500}, Status::Unknown},
        {{.body = "<html>"}, Status::Unknown},
        {{.body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[]}}})"},
         Status::Unknown}, // 一张单的回答都没有
        {{.status = 422}, Status::Refused},
        {{.body = R"({"status":"err","response":"x"})"}, Status::Refused},
    };
    auto place = [&] {
        return get<ExchangeReply>([&](auto cb) {
            client.place({{.asset = 0, .buy = true, .price = "1", .size = "1", .cl_id = 1}},
                         now_ms() + 5'000, cb);
        });
    };
    for (const auto& [reply, status] : cases) {
        ex.hook = [&, &reply = reply](const json&) { return std::optional(reply); };
        EXPECT_EQ(place().status, status) << reply.status << reply.body;
    }
    EXPECT_EQ(ex.count("order"), 6); // 哪一种都没有自动重发
    ex.server.close();
    ex.hook = {};
}

TEST_F(HyperliquidClient, NonceStrictlyIncreases) {
    ASSERT_TRUE(verify().ok());
    // 50 张在同一毫秒里排进去，编号也不能重复
    int done = 0;
    for (std::uint64_t i = 1; i <= 50; ++i)
        client.place({{.asset = 0, .buy = true, .price = "1", .size = "1", .cl_id = i}},
                     now_ms() + 5'000, [&](Result<ExchangeReply> r) { done += r.ok(); });
    ASSERT_TRUE(run_until([&] { return done == 50; }));
    EXPECT_EQ(ex.nonces.size(), static_cast<std::size_t>(ex.count("order")));
    EXPECT_TRUE(std::ranges::adjacent_find(ex.nonces, std::greater_equal<>{}) == ex.nonces.end());
}

TEST_F(HyperliquidClient, FillsArePaged) {
    ASSERT_TRUE(verify().ok());
    const std::int64_t t0 = now_ms() - 100'000;
    for (int i = 0; i < 2'500; ++i)
        ex.users[user].fills.push_back({{"coin", i % 2 ? "BTC" : "@107"}, // 一半是现货，不要
                                        {"px", "1.0"},
                                        {"sz", "1.0"},
                                        {"side", "B"},
                                        {"time", t0 + i / 10},
                                        {"oid", 1},
                                        {"crossed", true},
                                        {"fee", "0.0"},
                                        {"tid", i},
                                        {"feeToken", "USDC"}});
    const auto r = get<std::vector<Fill>>([&](auto cb) { client.fills_since(t0, cb); });
    ASSERT_TRUE(r.ok()) << r.error;
    std::set<std::uint64_t> tids;
    for (const auto& f : r.value)
        tids.insert(f.tid);
    EXPECT_EQ(tids.size(), 1'250u);
}

TEST_F(HyperliquidClient, NoCallbackAfterStop) {
    ASSERT_TRUE(verify().ok());
    int called = 0;
    client.cancel_all([&](Result<Nothing>) { ++called; });
    client.account([&](Result<AccountSnapshot>) { ++called; });
    client.stop();
    ex.server.close();
    io.restart();
    io.run_for(50ms);
    EXPECT_EQ(called, 0);
}

// ---- 限频 ----

TEST_F(HyperliquidClient, ThrottleLetsCancelGoFirst) {
    core::Histogram waited;
    Throttle t(io, 250, &waited); // 容量 125，每秒恢复约 2 个
    std::vector<std::string> order;
    auto job = [&](std::string name) {
        return [&order, name = std::move(name)](bool go) {
            order.push_back(go ? name : "放弃 " + name);
        };
    };
    t.run(Priority::Info, 125, job("大查询"));
    EXPECT_EQ(order.size(), 1u); // 有额度就当场发
    t.run(Priority::Info, 1, job("查询"));
    t.run(Priority::Order, 1, job("下单"));
    t.run(Priority::Cancel, 1, job("撤单"));
    t.owe(1); // 欠的权重在下单之前还，不挡撤单
    EXPECT_EQ(order.size(), 1u);
    ASSERT_TRUE(run_until([&] { return order.size() == 4; }));
    t.run(Priority::Cancel, 6, job("大撤单"));
    t.run(Priority::Order, 1, job("等不及的单")); // 大撤单要等 2.9 秒，下单只等 2 秒
    ASSERT_TRUE(run_until([&] { return order.size() == 6; }));
    EXPECT_EQ(order, (std::vector<std::string>{"大查询", "撤单", "下单", "查询", "放弃 等不及的单",
                                               "大撤单"}));
    EXPECT_EQ(waited.count(), 5u);

    // 429 之后一律不发，撤单也不行
    t.on_response(429, "1");
    t.run(Priority::Cancel, 1, job("封住"));
    EXPECT_EQ(order.size(), 6u);
    ASSERT_TRUE(run_until([&] { return order.size() == 7; }));
}

// ---- 死人开关 ----

class NullSink : public venues::EventSink {
public:
    std::vector<core::OrderStatus> statuses;
    void on_event(const core::Msg& m) override {
        if (const auto* e = std::get_if<core::Exec>(&m))
            statuses.push_back(e->report.status);
    }
};

// 直接驱动账户这一层，把「一分钟」缩短到 1.2 秒。
TEST_F(HyperliquidClient, DeadManIsRenewedWhileOrdersRestAndThenCleared) {
    Config c;
    core::Instrument in;
    in.id = 4;
    in.symbol = "BTC";
    in.price_exp = 1;
    in.qty_exp = 5;
    in.tick = in.lot = 1;
    c.market.instruments = {in};
    c.client = config;
    std::string logs;
    c.log = [&](std::string_view s) { logs += std::string(s) + "\n"; };
    Metrics metrics;
    NullSink sink;
    Context ctx{.io = io,
                .tls = tls,
                .config = c,
                .metrics = metrics,
                .throttle = Throttle(io, 1200),
                .sink = &sink};
    ctx.changed = [] {};
    ctx.dead_man_ms = 1'200;
    AccountLink link(ctx, account);
    asio::steady_timer beat(io);
    std::function<void()> tick = [&] {
        link.tick(core::mono_now_ns());
        beat.expires_after(10ms);
        beat.async_wait([&](const boost::system::error_code& ec) {
            if (!ec)
                tick();
        });
    };
    tick();
    ASSERT_TRUE(run_until([&] { return link.ready(); })) << logs;
    EXPECT_EQ(ex.count("scheduleCancel"), 0); // 没有挂单就不占额度

    core::OrderRequest r{.cl_id = 7,
                         .instrument_id = 4,
                         .side = core::Side::Buy,
                         .kind = core::OrderKind::PostOnly,
                         .price = 463'670,
                         .qty = 100};
    link.handle({.kind = core::GatewayCmd::Kind::New, .account_id = 1, .order = r});
    ASSERT_TRUE(run_until([&] { return ex.count("scheduleCancel") >= 4; }));
    std::vector<std::int64_t> times;
    for (const auto& a : ex.actions)
        if (a["type"] == "scheduleCancel")
            times.push_back(a["time"]);
    for (std::size_t i = 1; i < times.size(); ++i) {
        EXPECT_GT(times[i], times[i - 1] + 300);   // 剩三分之二时续，不是每一圈都续
        EXPECT_LT(times[i], times[i - 1] + 1'200); // 没有断档
    }
    link.handle({.kind = core::GatewayCmd::Kind::Cancel, .account_id = 1, .order = r});
    // 没有挂单了：取消定时，免得白白触发一次
    ASSERT_TRUE(run_until([&] {
        return ex.actions.back()["type"] == "scheduleCancel" && !ex.actions.back().contains("time");
    }));
    EXPECT_EQ(sink.statuses.back(), core::OrderStatus::Canceled);
    beat.cancel();
    link.stop();
    io.restart();
    io.poll();
}

} // namespace

// 客户端单独用（独立守护进程就是这么用的）、限频排队、死人开关的续期。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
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
#include "market.hpp"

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

// 收到平仓单就把那个持仓去掉，reject 里的不收，并给出原因
class HyperliquidFlatten : public HyperliquidClient {
protected:
    std::map<std::string, std::string> rejects, books; // 品种 → 拒绝的原因、盘口的回答
    std::map<std::string, json> orders;                // 品种 → 收到的平仓单

    HyperliquidFlatten() {
        ex.hook = [this](const json& q) -> std::optional<FakeExchange::Reply> {
            if (q["type"] == "l2Book" && books.contains(q["coin"]))
                return FakeExchange::Reply{.body = books.at(q["coin"])};
            if (q["type"] != "order")
                return {};
            static const char* const coins[] = {"BTC", "ETH", "SOL", "NEW"};
            const std::string coin = coins[q["orders"][0]["a"].get<std::size_t>()];
            orders[coin] = q["orders"][0];
            if (rejects.contains(coin))
                return FakeExchange::Reply{
                    .body = json{{"status", "ok"},
                                 {"response",
                                  {{"type", "order"},
                                   {"data", {{"statuses", {{{"error", rejects.at(coin)}}}}}}}}}
                                .dump()};
            json rest = json::array();
            for (const auto& p : ex.users[user].positions)
                if (p["position"]["coin"] != coin)
                    rest.push_back(p);
            ex.users[user].positions = rest;
            return FakeExchange::Reply{
                .body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                        R"({"filled":{"totalSz":"1","avgPx":"1","oid":1}}]}}})"};
        };
    }
    void hold_positions(json list) { ex.users[user].positions = std::move(list); }
    Result<std::size_t> flatten() {
        return get<std::size_t>([&](auto cb) { client.flatten(100, cb); });
    }
};

TEST_F(HyperliquidFlatten, ClosesEveryPosition) {
    ASSERT_TRUE(verify().ok());
    hold_positions({position("BTC", "-0.01", "0.0"), position("SOL", "3.5", "0.0")});
    const auto r = flatten();
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.value, 0u);
    EXPECT_EQ(r.error, "");
    ASSERT_EQ(orders.size(), 2u);
    for (const auto& [coin, o] : orders) {
        EXPECT_EQ(o["r"], true);
        EXPECT_EQ(o["t"]["limit"]["tif"], "Ioc");
    }
    // 多头卖出：买一 46367 让 1% 是 45903.33，5 位有效数字往下取
    EXPECT_EQ(orders["SOL"]["b"], false);
    EXPECT_EQ(orders["SOL"]["p"], "45903");
    EXPECT_EQ(orders["SOL"]["s"], "3.5");
    // 空头买回：卖一 46368 让 1% 是 46831.68，往上取
    EXPECT_EQ(orders["BTC"]["b"], true);
    EXPECT_EQ(orders["BTC"]["p"], "46832");
    EXPECT_EQ(orders["BTC"]["s"], "0.01");
    // 没有持仓时什么都不发
    const int sent = ex.count("order");
    EXPECT_TRUE(flatten().ok());
    EXPECT_EQ(ex.count("order"), sent);
}

// 一个品种出问题，不能耽误别的：守护进程正是在异常的时候才用它
TEST_F(HyperliquidFlatten, OneBadCoinDoesNotBlockTheOthers) {
    ASSERT_TRUE(verify().ok());
    const std::vector<std::pair<std::string, std::string>> bad{
        {R"({"levels":[[],[{"px":"46368.0"}]]})", "SOL 没平：盘口上没有对手盘"}, // 多头要买盘
        {"<html>", "SOL 没平：查盘口失败"},
    };
    for (const auto& [book, why] : bad) {
        orders.clear();
        books["SOL"] = book;
        // 有问题的先处理、后处理都一样
        for (const json& list :
             {json::array({position("BTC", "0.5", "0"), position("SOL", "3.5", "0")}),
              json::array({position("SOL", "3.5", "0"), position("BTC", "0.5", "0")})}) {
            hold_positions(list);
            const auto r = flatten();
            ASSERT_TRUE(r.ok()) << r.error;
            EXPECT_EQ(r.value, 1u);
            EXPECT_NE(r.error.find(why), std::string::npos) << r.error;
            EXPECT_TRUE(orders.contains("BTC"));
            EXPECT_FALSE(orders.contains("SOL"));
        }
    }
    // 用不到的那一边是空的，照样平
    books["SOL"] = R"({"levels":[[{"px":"46367.0"}],[]]})";
    EXPECT_EQ(flatten().value, 0u);
    // 被拒绝的要说原因
    books.clear();
    rejects["SOL"] = "Price too far from oracle asset=2";
    hold_positions({position("SOL", "3.5", "0"), position("BTC", "0.5", "0")});
    const auto r = flatten();
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value, 1u);
    EXPECT_EQ(r.error, "SOL 没平：Price too far from oracle asset=2");
}

TEST_F(HyperliquidFlatten, ClosesIsolatedAndNewlyListedCoins) {
    ASSERT_TRUE(verify().ok());
    hold_positions({position("BTC", "0.5", "0.0"), position("SOL", "3.5", "0.0", "isolated"),
                    position("NEW", "7", "0.0")});
    // 逐仓的、不认识的都不挡着看权益
    const auto a = get<AccountSnapshot>([&](auto cb) { client.account(cb); });
    ASSERT_TRUE(a.ok()) << a.error;
    EXPECT_EQ(a.value.equity, 100'050'000'000);
    ASSERT_EQ(a.value.positions.size(), 3u);
    EXPECT_EQ(a.value.problem(), "SOL 的持仓是逐仓，只支持全仓");

    auto r = flatten();
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.value, 1u); // 重拉了品种表还是没有
    EXPECT_EQ(r.error, "NEW 没平：NEW 的持仓不在品种表里");
    EXPECT_TRUE(orders.contains("BTC") && orders.contains("SOL"));
    ex.more_coins = R"(,{"name":"NEW","szDecimals":0})";
    r = flatten();
    EXPECT_EQ(r.value, 0u) << r.error;
    EXPECT_EQ(orders["NEW"]["s"], "7");
}

// 没核对过（例如核对的第一步就断网了）也要能用，不能因为没有品种表就说「都撤完了」
TEST_F(HyperliquidClient, CancelAllLoadsUniverseItself) {
    auto add = [&](const std::string& coin) {
        ex.users[user].orders.push_back(
            {{"order", {{"coin", coin}, {"oid", 5 + ex.users[user].orders.size()}, {"sz", "1"}}},
             {"status", "open"}});
    };
    add("BTC");
    add("@107"); // 现货、别的交易区、事件合约不归我们管
    add("PURR/USDC");
    add("xyz:NVDA");
    add("#10");
    bool down = true;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "meta" && down)
            return FakeExchange::Reply{.status = 500};
        return {};
    };
    auto cancel_all = [&] { return get<Nothing>([&](auto cb) { client.cancel_all(cb); }); };
    EXPECT_FALSE(cancel_all().ok());
    EXPECT_EQ(ex.users[user].orders[0]["status"], "open");
    down = false;
    // 假交易所列挂单时不分市场，撤完 BTC 之后还会列出别的，都应当跳过
    const auto r = cancel_all();
    EXPECT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(ex.users[user].orders[0]["status"], "canceled");
    EXPECT_EQ(ex.count("cancel"), 1);

    add("NEW"); // 启动之后才上架的
    add("ETH");
    const auto bad = cancel_all();
    EXPECT_FALSE(bad.ok());
    EXPECT_EQ(bad.error, "NEW 不在品种表里，它的挂单撤不掉");
    EXPECT_EQ(ex.users[user].orders.back()["status"], "canceled"); // 认识的先撤了
    ex.more_coins = R"(,{"name":"NEW","szDecimals":0})";
    EXPECT_TRUE(cancel_all().ok());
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

    // 429 之后一律不发，撤单也不行。用一个满的桶，不然本来就发不出去
    Throttle full(io, 1200);
    full.run(Priority::Cancel, 1, job("没封"));
    EXPECT_EQ(order.size(), 7u);
    full.on_response(429, "1");
    full.run(Priority::Cancel, 1, job("封住"));
    EXPECT_EQ(order.size(), 7u);
    ASSERT_TRUE(run_until([&] { return order.size() == 8; }));
}

// 历史结算这个接口按返回的条数另计权重，每 20 条 1 个
TEST_F(HyperliquidClient, FundingHistoryPaysForRows) {
    Throttle t(io, 250); // 容量 125
    Client c(io, tls, config, t);
    ex.chain_ms = 499 * 3'600'000;
    using Rows = std::vector<std::pair<std::int64_t, std::int64_t>>;
    const auto r = get<Rows>([&](auto cb) { c.funding("BTC", 0, cb); });
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.value.size(), 500u);
    bool sent = false; // 查询本身 21，剩 104；再扣 25 条数的，就不够 95 了
    t.run(Priority::Info, 95, [&](bool) { sent = true; });
    EXPECT_FALSE(sent);
}

// 额度紧的时候，单张撤单和全撤（包括它列挂单的那一步）都排在已经等着的查询前面
TEST_F(HyperliquidClient, CancelsOvertakeQueuedQueries) {
    ASSERT_TRUE(verify().ok());
    ASSERT_TRUE(get<ExchangeReply>([&](auto cb) {
                    client.place({{.asset = 0, .buy = true, .price = "1", .size = "1", .cl_id = 1}},
                                 now_ms() + 5'000, cb);
                }).ok());
    core::Instrument in;
    in.symbol = "BTC";
    in.price_exp = 1;
    in.qty_exp = 5;
    // 一个已经发出去、迟迟不回答的查询，占着查询那条连接
    bool held = false;
    ex.hold = [&](const json& q) { return q["type"] == "candleSnapshot" && (held = true); };
    client.candles(in, now_ms() - 60'000, now_ms(), [](auto) {});
    ASSERT_TRUE(run_until([&] { return held; }));
    // 一个在限频排队的：桶的容量 600，前面用掉 144，再占掉 420，剩下的够撤单，不够它的 104
    throttle.run(Priority::Info, 420, [](bool) {});
    bool query_went_first = false;
    throttle.run(Priority::Info, 104, [&](bool) { query_went_first = true; });
    EXPECT_TRUE(get<ExchangeReply>([&](auto cb) { client.cancel(0, 1, cb); }).ok());
    EXPECT_FALSE(query_went_first);
    EXPECT_TRUE(get<Nothing>([&](auto cb) { client.cancel_all(cb); }).ok());
    EXPECT_FALSE(query_went_first);
    EXPECT_EQ(ex.infos.back()["type"], "openOrders");
}

// ---- 耗时 ----

// 两张单一起发：第二张要等第一张的回答收完才写得出去，等的时间算在「写出去之前」
TEST_F(HyperliquidClient, QueueingCountsAsTimeToWire) {
    ClientMetrics metrics;
    Client c(io, tls, config, throttle, &account, &metrics);
    std::int64_t since = 0;
    ex.hold = [&](const json& q) {
        if (q["type"] != "order" || q["orders"][0]["c"] != cloid_of(1))
            return false;
        since = since ? since : now_ms();
        return now_ms() - since < 500;
    };
    int done = 0;
    for (const std::uint64_t id : {1, 2})
        c.place({{.asset = 0, .buy = true, .price = "1", .size = "1", .cl_id = id}},
                now_ms() + 5'000, [&](Result<ExchangeReply> r) { done += r.ok(); });
    ASSERT_TRUE(run_until([&] { return done == 2; }));
    EXPECT_EQ(metrics.sign.count(), 2u);
    EXPECT_GE(metrics.sign.max(), 490'000'000);         // 第二张等的
    EXPECT_LT(metrics.sign.quantile(0.5), 250'000'000); // 第一张没等
    EXPECT_GE(metrics.round_trip.max(), 490'000'000);   // 第一张的往返
    EXPECT_LT(metrics.round_trip.quantile(0.5), 250'000'000);
}

// ---- 死人开关和心跳 ----

class NullSink : public venues::EventSink {
public:
    std::vector<core::OrderStatus> statuses;
    void on_event(const core::Msg& m) override {
        if (const auto* e = std::get_if<core::Exec>(&m))
            statuses.push_back(e->report.status);
    }
};

// 直接驱动账户和行情这两层，定时用的钟由测试给。
class HyperliquidParts : public HyperliquidClient {
protected:
    Config c;
    std::string logs;
    Metrics metrics;
    NullSink sink;
    std::unique_ptr<Context> ctx;
    std::int64_t skip_ns = 0; // 假装过了这么久
    asio::steady_timer beat{io};
    std::function<void()> tick;
    std::uint64_t last_id = 0;
    int beats = 0;

    HyperliquidParts() {
        core::Instrument in;
        in.id = 4;
        in.symbol = "BTC";
        in.price_exp = 1;
        in.qty_exp = 5;
        in.tick = in.lot = 1;
        c.market = {.instruments = {in}, .bars_from_ns = now_ms() / 60'000 * 60'000'000'000};
        c.client = config;
        c.log = [&](std::string_view s) { logs += std::string(s) + "\n"; };
        ctx.reset(new Context{.io = io,
                              .tls = tls,
                              .config = c,
                              .metrics = metrics,
                              .throttle = Throttle(io, 1200),
                              .sink = &sink});
        ctx->changed = [] {};
    }
    template <class Part> void drive(Part& part) {
        tick = [&] {
            part.tick(core::mono_now_ns() + skip_ns);
            ++beats;
            beat.expires_after(10ms);
            beat.async_wait([&](const boost::system::error_code& ec) {
                if (!ec)
                    tick();
            });
        };
        tick();
    }
    void finish() { // 收掉还在排队的定时器，它们引用着测试里的局部变量
        beat.cancel();
        io.restart();
        io.poll();
    }
    core::OrderRequest post(AccountLink& link) {
        const core::OrderRequest r{.cl_id = ++last_id,
                                   .instrument_id = 4,
                                   .side = core::Side::Buy,
                                   .kind = core::OrderKind::PostOnly,
                                   .price = 463'670,
                                   .qty = 100};
        link.handle({.kind = core::GatewayCmd::Kind::New, .account_id = 1, .order = r});
        return r;
    }
};

// 把「一分钟」缩短到 1.2 秒。
TEST_F(HyperliquidParts, DeadManIsRenewedWhileOrdersRestAndThenCleared) {
    ctx->dead_man_ms = 1'200;
    AccountLink link(*ctx, account);
    drive(link);
    ASSERT_TRUE(run_until([&] { return link.ready(); })) << logs;
    EXPECT_EQ(ex.count("scheduleCancel"), 0); // 没有挂单就不占额度

    const auto r = post(link);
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
    link.stop();
    finish();
}

// 交易所不让设、配置又允许没有：照样挂单，但过一会儿要再试，让设了就补上
TEST_F(HyperliquidParts, WaivedDeadManIsTriedAgain) {
    c.allow_without_dead_man = true;
    AccountLink link(*ctx, account);
    drive(link);
    ASSERT_TRUE(run_until([&] { return link.ready(); })) << logs;
    ex.hook = [](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "scheduleCancel")
            return {};
        return FakeExchange::Reply{
            .body = R"({"status":"err","response":"Cannot set scheduled cancel time until )"
                    R"(enough volume traded"})"};
    };
    for (std::size_t n = 1; n <= 2; ++n) {
        post(link);
        ASSERT_TRUE(run_until([&] { return sink.statuses.size() == n; })) << logs;
        EXPECT_EQ(sink.statuses.back(), core::OrderStatus::New);
    }
    ASSERT_TRUE(run_until([&, from = beats] { return beats > from + 10; }));
    EXPECT_EQ(ex.count("scheduleCancel"), 1); // 不是每张单、每一圈都去碰一次
    EXPECT_EQ(metrics.without_dead_man, 1);
    ex.hook = {};
    skip_ns = 601'000'000'000;
    ASSERT_TRUE(run_until([&] { return metrics.without_dead_man == 0; })) << logs;
    EXPECT_EQ(ex.count("scheduleCancel"), 2);
    link.stop();
    finish();
}

// 官方规定 60 秒没有消息就断开，WebSocket 自带的 ping 不算，要自己发
TEST_F(HyperliquidParts, ApplicationPingOnBothConnections) {
    AccountLink link(*ctx, account);
    Market market(*ctx);
    struct Both {
        AccountLink& link;
        Market& market;
        void tick(std::int64_t mono) {
            link.tick(mono);
            market.tick(mono);
        }
    } both{link, market};
    drive(both);
    ASSERT_TRUE(run_until([&] {
        return link.ready() && ex.subscribed("userFills", user) && ex.subscribed("candle", "BTC");
    })) << logs;
    EXPECT_EQ(ex.pings("userFills", user) + ex.pings("candle", "BTC"), 0);
    skip_ns = 31'000'000'000;
    ASSERT_TRUE(run_until(
        [&] { return ex.pings("userFills", user) == 1 && ex.pings("candle", "BTC") == 1; }));
    link.stop();
    market.stop();
    finish();
}

} // namespace

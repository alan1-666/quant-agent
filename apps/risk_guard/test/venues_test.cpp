// 三家的适配，对着各家的假交易所跑。两份 fake_exchange.hpp 同名，用相对路径区分。

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>

#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>

#include "../../../libs/venues/binance/test/fake_exchange.hpp"
#include "../../../libs/venues/hyperliquid/test/fake_exchange.hpp"
#include "../../../libs/venues/uniswap_v3/test/fake_chain.hpp"
#include "world.hpp"

using namespace quant;
using namespace quant::guard;
using namespace quant::guard::test;
namespace bn = quant::venues::binance;
namespace hl = quant::venues::hyperliquid;
namespace uni = quant::venues::uniswap_v3;

namespace {

std::string error_of(asio::io_context& io, asio::awaitable<void> op) {
    try {
        test::run(io, std::move(op));
        return "";
    } catch (const std::exception& e) {
        return e.what();
    }
}

// 用一个 Guard 把真的适配跑完整一遍：越线 → 撤单 → 平仓 → 归零。io 之后不能再用。
void expect_guard_clears(asio::io_context& io, asio::ssl::context& tls,
                         std::unique_ptr<Venue> venue, const std::function<bool()>& flat) {
    Dir dir;
    Config c;
    c.state_dir = dir.str();
    c.port = 0;
    c.trader_port = 1;
    c.interval = 2ms;
    c.retry = 2ms;
    c.accounts.push_back({.id = 7, .symbols = {"没有这个品种"}, .gateway = {}});
    std::vector<std::unique_ptr<Venue>> venues;
    venues.push_back(std::move(venue));
    Guard g(io, tls, std::move(c), std::move(venues), {});
    g.start();
    const auto cleared = [&] {
        return g.port() != 0 &&
               json::parse(
                   http(io, tls, g.port(), {.target = "/state"}).body)["accounts"][0]["positions"]
                   .empty();
    };
    ASSERT_TRUE(run_until(io, [&] { return flat(); }));
    ASSERT_TRUE(poll_until(io, cleared));
    EXPECT_TRUE(load_marks(dir / "state.json").at(7).tripped);
    io.stop();
}

// ---- 币安 ----

class BinanceVenue : public testing::Test {
protected:
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    bn::test::FakeExchange ex{io};
    std::unique_ptr<Venue> venue;
    bool no_table = false; // 品种表拉不到
    json table;

    static json symbol(const std::string& name, const char* tick, const char* step,
                       const char* max_qty, const char* up, const char* down) {
        return {
            {"symbol", name},
            {"filters",
             {{{"filterType", "PRICE_FILTER"}, {"tickSize", tick}},
              {{"filterType", "LOT_SIZE"}, {"stepSize", step}, {"maxQty", max_qty}},
              {{"filterType", "MIN_NOTIONAL"}, {"notional", "50"}},
              {{"filterType", "PERCENT_PRICE"}, {"multiplierUp", up}, {"multiplierDown", down}}}}};
    }
    static json position(const std::string& name, const std::string& qty, const std::string& mark,
                         const std::string& notional) {
        return {{"symbol", name},      {"positionSide", "BOTH"},  {"positionAmt", qty},
                {"entryPrice", mark},  {"liquidationPrice", "0"}, {"markPrice", mark},
                {"notional", notional}};
    }

    void SetUp() override {
        table = {symbol("BTCUSDT", "0.10", "0.001", "120", "1.0300", "0.9700"),
                 symbol("ETHUSDT", "0.01", "0.001", "2000", "1.1500", "0.8500"),
                 symbol("XRPUSDT", "0.0001", "0.1", "1000000", "1.1500", "0.8500"),
                 symbol("币安人生USDT", "0.0001", "1", "1000000", "1.1500", "0.8500"),
                 symbol("BADUSDT", "x", "1", "1000000", "1.1500", "0.8500")};
        ex.before = [this](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
            if (r.path != "/fapi/v1/exchangeInfo")
                return {};
            if (no_table)
                return bn::test::Reply{.status = 500};
            return bn::test::Reply{.body = json{{"symbols", table}}.dump()};
        };
        // 成交了的只减仓单要反映到持仓上
        ex.after = [this](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
            if (r.method == "POST" && r.path == "/fapi/v1/order")
                settle_last();
            return {};
        };
        venue = make();
    }
    std::unique_ptr<Venue> make(std::set<std::string> symbols = {"BTCUSDT"}) {
        bn::Config c;
        c.rest = ex.endpoint();
        c.accounts = {{.account_id = 7, .credentials = {ex.users[0].key, ex.users[0].secret}}};
        return make_binance(io, tls, std::move(c), std::move(symbols));
    }
    void settle_last() {
        if (ex.orders.empty())
            return;
        const auto& o = ex.orders.back();
        EXPECT_EQ(o.reduce_only, "true");
        EXPECT_EQ(o.tif, "IOC");
        json rest = json::array();
        for (json& p : ex.users[0].positions) {
            if (p["symbol"] == o.symbol) {
                const std::int64_t had = *core::parse_fixed(p["positionAmt"].get<std::string>(), 3);
                const std::int64_t left = had + (o.side == "BUY" ? o.executed : -o.executed);
                EXPECT_LE(std::abs(left), std::abs(had));
                p["positionAmt"] = core::format_fixed(left, 3);
                if (left == 0)
                    continue;
            }
            rest.push_back(p);
        }
        ex.users[0].positions = rest;
    }
    View look() { return run(io, venue->look()); }
    std::string flatten(std::int64_t band) { return run(io, venue->flatten(band)); }
};

TEST_F(BinanceVenue, SeesEverythingEvenWithoutTheSymbolTable) {
    no_table = true;
    ex.users[0].positions = {position("BTCUSDT", "-0.020", "45100.04", "-902.0008"),
                             position("BTCUSDT_261225", "1", "45000", "45000"),
                             position("ETHUSDT", "0.000", "2000", "0")};
    const View v = look();
    EXPECT_EQ(v.equity, 101'050'000'000);
    EXPECT_LT(std::abs(v.time_ns - core::utc_now_ns()), 5'000'000'000);
    ASSERT_EQ(v.positions.size(), 2u);
    EXPECT_EQ(v.positions[0].symbol, "BTCUSDT");
    EXPECT_EQ(v.positions[0].qty, "-0.02000000");
    EXPECT_EQ(v.positions[0].notional, 90'200'080'000);
    EXPECT_EQ(v.positions[1].symbol, "BTCUSDT_261225");
    // 平仓时才需要品种表，拉不到就说出来，一张单都不发
    EXPECT_NE(flatten(500'000).find("HTTP 500"), std::string::npos);
    EXPECT_EQ(ex.placed(), 0);
    EXPECT_NE(error_of(io, venue->check()), "");
}

TEST_F(BinanceVenue, FlattensLongAndShortWithinTheBand) {
    ex.users[0].positions = {position("BTCUSDT", "-0.020", "45100.04", "-902.0008"),
                             position("ETHUSDT", "1.500", "2000.00", "3000"),
                             position("BTCUSDT_261225", "1", "45000", "45000")};
    (void)look();
    const std::string why = flatten(500'000); // 0.5%
    // 交割合约平不了，要说出来，不能挡着别的
    EXPECT_NE(why.find("BTCUSDT_261225 平不了"), std::string::npos) << why;
    ASSERT_EQ(ex.orders.size(), 2u);
    // 买回：标记价按这个品种的精度是 45100.0，× 1.005 = 45325.5
    EXPECT_EQ(ex.orders[0].side, "BUY");
    EXPECT_EQ(ex.orders[0].price, 4'532'550);
    EXPECT_EQ(ex.orders[0].qty, 20);
    EXPECT_EQ(ex.orders[1].side, "SELL");
    EXPECT_EQ(ex.orders[1].price, 199'000);
    EXPECT_EQ(ex.orders[1].qty, 1'500);
    // 号段：最高位是 1
    EXPECT_GE(std::stoull(ex.orders[0].cl_id.substr(1)), 1ULL << 63);
    EXPECT_EQ(look().positions.size(), 1u);
}

TEST_F(BinanceVenue, BandNeverExceedsWhatTheExchangeAccepts) {
    ex.users[0].positions = {position("BTCUSDT", "0.020", "45000.00", "900")};
    (void)look();
    (void)flatten(5'000'000); // 要 5%，币安这个品种只收 3% 以内
    ASSERT_EQ(ex.orders.size(), 1u);
    EXPECT_EQ(ex.orders[0].price, 4'378'500); // 45000 × (1 - 2.7%)
}

TEST_F(BinanceVenue, BigPositionIsSplitAcrossCalls) {
    table[0] = symbol("BTCUSDT", "0.10", "0.001", "0.015", "1.0300", "0.9700");
    ex.users[0].positions = {position("BTCUSDT", "0.040", "45000.00", "1800")};
    for (const char* left : {"0.025", "0.010"}) {
        (void)look();
        EXPECT_EQ(flatten(500'000), "");
        EXPECT_EQ(look().positions.at(0).qty, left);
    }
    EXPECT_EQ(flatten(500'000), "");
    EXPECT_TRUE(look().positions.empty());
}

// 下单没有回音：查清楚之前不许再下单
TEST_F(BinanceVenue, UnknownOrderIsResolvedNotResent) {
    ex.users[0].positions = {position("BTCUSDT", "0.020", "45000.00", "900"),
                             position("ETHUSDT", "1.000", "2000.00", "2000")};
    (void)look();
    int queries = 0;
    ex.after = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.path != "/fapi/v1/order")
            return {};
        if (r.method == "POST") {
            settle_last();
            if (r.get("symbol") == "BTCUSDT")
                return bn::test::Reply{.drop = true}; // 成交了，但是没有收到
            return {};
        }
        // 头两次查不到：单子可能还没落库
        if (++queries <= 2)
            return bn::test::error(400, -2013);
        return {};
    };
    const std::string why = flatten(500'000);
    EXPECT_NE(why.find("BTCUSDT"), std::string::npos) << why;
    EXPECT_EQ(ex.placed(), 2); // 每个品种一张，不清楚的没有重发，也没有挡着 ETH
    EXPECT_EQ(queries, 3);
    EXPECT_TRUE(look().positions.empty());
}

// 一直查不到：等过了请求的有效期才算有结论
TEST_F(BinanceVenue, LostOrderIsGivenUpOnlyAfterItExpires) {
    ex.users[0].positions = {position("BTCUSDT", "0.020", "45000.00", "900")};
    (void)look();
    const auto table_reply = ex.before;
    ex.before = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return bn::test::Reply{.drop = true}; // 没收到
        return table_reply(r);
    };
    const auto start = std::chrono::steady_clock::now();
    EXPECT_NE(flatten(500'000), "");
    EXPECT_GE(std::chrono::steady_clock::now() - start, bn::kRecvWindow);
    EXPECT_EQ(ex.placed(), 1);
    EXPECT_EQ(look().positions.size(), 1u);
}

TEST_F(BinanceVenue, CancelsAllSymbolsAndConfirms) {
    const auto open = [&](const std::string& name) {
        ex.orders.push_back({.account = 0,
                             .id = 9'000 + static_cast<std::int64_t>(ex.orders.size()),
                             .cl_id = "q" + std::to_string(ex.orders.size() + 1),
                             .symbol = name,
                             .side = "BUY",
                             .tif = "GTX",
                             .reduce_only = "false",
                             .price = 100,
                             .qty = 10});
    };
    open("BTCUSDT");
    open("BTCUSDT");
    open("ETHUSDT");
    run(io, venue->cancel_all());
    EXPECT_TRUE(std::ranges::none_of(ex.orders, &bn::test::FakeOrder::open));
    EXPECT_EQ(ex.count("DELETE", "/fapi/v1/allOpenOrders"), 2);
    // 说撤了但是还在：不能当成撤完了。别的品种照撤
    open("BTCUSDT");
    open("ETHUSDT");
    ex.before = [](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.path == "/fapi/v1/allOpenOrders" && r.get("symbol") == "BTCUSDT")
            return bn::test::error(400, -1003, "忙");
        return {};
    };
    const std::string why = error_of(io, venue->cancel_all());
    EXPECT_NE(why.find("BTCUSDT"), std::string::npos) << why;
    EXPECT_FALSE(ex.orders.back().open());
}

TEST_F(BinanceVenue, CheckFindsWhatWouldBlockFlattening) {
    EXPECT_EQ(error_of(io, venue->check()), "");
    ex.users[0].config["canTrade"] = false;
    EXPECT_NE(error_of(io, venue->check()).find("不能交易"), std::string::npos);
    ex.users[0].config["canTrade"] = true;
    ex.users[0].config["dualSidePosition"] = true;
    EXPECT_NE(error_of(io, venue->check()).find("双向"), std::string::npos);
    ex.users[0].config["dualSidePosition"] = false;
    venue = make({"BADUSDT"});
    EXPECT_NE(error_of(io, venue->check()).find("BADUSDT 用不了：币安的品种表里有看不懂的数 x"),
              std::string::npos);
    venue = make({"BTCUSDT", "BTCUSD"});
    EXPECT_NE(error_of(io, venue->check()).find("BTCUSD 用不了"), std::string::npos);
}

TEST_F(BinanceVenue, GuardClearsTheAccount) {
    ex.users[0].positions = {position("ETHUSDT", "-1.500", "2000.00", "-3000")};
    expect_guard_clears(io, tls, std::move(venue), [&] { return ex.users[0].positions.empty(); });
}

// ---- Hyperliquid ----

class HyperliquidVenue : public testing::Test {
protected:
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    hl::test::FakeExchange ex{io};
    std::string user;
    std::unique_ptr<Venue> venue;
    std::vector<hl::test::json> orders;
    std::string reject;

    static evm::PrivateKey key(const std::string& name) {
        return evm::PrivateKey(evm::keccak256("quant-guard-test-" + name).be);
    }
    void SetUp() override {
        hl::Config c;
        c.client = {.api = ex.server.endpoint(), .mainnet = false};
        const auto master = key("master").address();
        user = evm::to_hex(master.bytes);
        ex.users[user];
        ex.agents[evm::to_hex(key("agent").address().bytes)] = user;
        c.accounts.push_back(
            {.account_id = 7, .api_key = key("agent"), .master = master, .leverage = 1});
        ex.hook = [this](const hl::test::json& q) -> std::optional<hl::test::FakeExchange::Reply> {
            if (q["type"] != "order")
                return {};
            orders.push_back(q["orders"][0]);
            if (reject.empty()) {
                ex.users[user].positions = hl::test::json::array();
                return {};
            }
            return hl::test::FakeExchange::Reply{.body = reject};
        };
        venue = make_hyperliquid(io, tls, std::move(c), {"BTC"},
                                 std::make_shared<hl::Throttle>(io, 1200));
    }
};

TEST_F(HyperliquidVenue, LooksAndFlattens) {
    ex.users[user].positions = {hl::test::position("BTC", "-0.01", "1.5"),
                                hl::test::position("NEW", "7", "0.0")};
    const View v = run(io, venue->look());
    EXPECT_EQ(v.equity, 100'050'000'000);
    EXPECT_LT(std::abs(v.time_ns - core::utc_now_ns()), 5'000'000'000);
    ASSERT_EQ(v.positions.size(), 2u);
    EXPECT_EQ(v.positions[0].qty, "-0.01000");
    // 空头：0.01 × 46000.12345678 - 1.5（赚了，市值变小），均价按 1 位小数算
    EXPECT_NEAR(static_cast<double>(v.positions[0].notional), 458.5 * 1e8, 0.01 * 1e8);
    EXPECT_EQ(v.positions[1].symbol, "NEW"); // 表里没有，也要看得见
    EXPECT_EQ(v.positions[1].qty, "");

    ex.users[user].positions = {hl::test::position("BTC", "-0.01", "1.5")};
    EXPECT_EQ(run(io, venue->flatten(1'000'000)), "");
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0]["p"], "46832"); // 卖一 46368 × 1.01，和 1% 的价格带对得上
    EXPECT_EQ(orders[0]["r"], true);
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 单子没有 cl_id，查不了。没成的那次，要等它的 5 秒有效期过去才能返回，上层才会再下
TEST_F(HyperliquidVenue, WaitsOutTheExpiryBeforeReturning) {
    ex.users[user].positions = {hl::test::position("BTC", "0.01", "0.0")};
    reject = "<html>"; // 不知道成没成
    (void)run(io, venue->look());
    const auto start = std::chrono::steady_clock::now();
    EXPECT_NE(run(io, venue->flatten(500'000)), "");
    EXPECT_GE(std::chrono::steady_clock::now() - start, 5s);
    EXPECT_EQ(orders.size(), 1u);
    reject.clear();
    EXPECT_EQ(run(io, venue->flatten(500'000)), "");
    EXPECT_EQ(orders.size(), 2u);
}

TEST_F(HyperliquidVenue, CancelAndCheck) {
    ex.users[user].orders.push_back(
        {{"order", {{"coin", "BTC"}, {"oid", 5}, {"sz", "1"}}}, {"status", "open"}});
    run(io, venue->cancel_all());
    EXPECT_EQ(ex.users[user].orders[0]["status"], "canceled");
    EXPECT_EQ(error_of(io, venue->check()), "");
    ex.agents.clear(); // API 钱包过期，或者被新的顶掉了
    EXPECT_NE(error_of(io, venue->check()), "");
}

TEST_F(HyperliquidVenue, GuardClearsTheAccount) {
    ex.users[user].positions = {hl::test::position("BTC", "0.01", "0.0")};
    expect_guard_clears(io, tls, std::move(venue),
                        [&] { return ex.users[user].positions.empty(); });
}

// ---- Uniswap ----

class UniswapVenue : public testing::Test {
protected:
    Dir dir;
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    uni::test::FakeChain chain;
    uni::test::FakeNode node{chain};
    std::unique_ptr<net::test::Server> server;
    uni::Config config;
    const std::string key = evm::keccak256("quant-guard-uniswap-test").hex();
    evm::Address me = evm::PrivateKey::from_hex(key).address();
    asio::steady_timer miner{io};
    std::unique_ptr<Venue> venue;

    void SetUp() override {
        chain.genesis(core::utc_now_ns() / 1'000'000'000 - 1, uni::test::kSqrtPrice);
        auto& w = chain.wallet(me);
        w.nonce = 7;
        w.eth = uni::test::Int(1) << 57; // 0.14 ETH
        w.usdc = 5'000'000'000;
        w.weth = uni::test::Int(1'000'000'000'000'000'000);
        server = std::make_unique<net::test::Server>(io, nullptr, node.script());
        config.market.instruments = {uni::test::weth_usdc()};
        config.nodes = {"http://127.0.0.1:" + std::to_string(server->endpoint().port) + "/x"};
        config.accounts = {{.account_id = 7, .private_key = key}};
        config.journal_dir = dir.str();
        config.receipt_poll_ms = 2;
        config.resend_after_ms = 60;
        config.request_timeout_ms = 2'000;
        config.calls_per_second = 1'000'000;
        mine();
        venue = make_uniswap(io, tls, config);
    }
    void mine() {
        miner.expires_after(5ms);
        miner.async_wait([this](boost::system::error_code ec) {
            if (ec)
                return;
            chain.mine();
            mine();
        });
    }
};

TEST_F(UniswapVenue, SellsEverythingAndIgnoresDust) {
    const View before = run(io, venue->look());
    ASSERT_EQ(before.positions.size(), 1u);
    EXPECT_EQ(before.positions[0].qty, "1.0000");
    EXPECT_LT(std::abs(before.time_ns - core::utc_now_ns()), 60'000'000'000);
    EXPECT_EQ(before.equity, 5'000 * kMoneyOne + before.positions[0].notional);
    EXPECT_EQ(error_of(io, venue->check()), "");

    EXPECT_EQ(run(io, venue->flatten(1'000'000)), "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
    chain.wallet(me).weth = uni::test::Int(90'000'000'000'000); // 0.00009，不到最小的一格
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
    EXPECT_EQ(run(io, venue->flatten(1'000'000)), "");
}

TEST_F(UniswapVenue, SaysWhyNothingWasSold) {
    (void)run(io, venue->look());
    chain.force_revert = "Too little received";
    EXPECT_NE(run(io, venue->flatten(10'000)), "");
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    chain.force_revert.clear();
    EXPECT_EQ(run(io, venue->flatten(1'000'000)), "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 上一个进程发出去一笔就没了。这一个要先查清那笔，才能接着卖
TEST_F(UniswapVenue, PicksUpTheTradeLeftByTheLastRun) {
    venue.reset(); // 放开流水文件
    chain.frozen = me;
    {
        asio::io_context old;
        const auto dying = make_uniswap(old, tls, config);
        asio::co_spawn(
            old,
            [&]() -> asio::awaitable<void> {
                (void)co_await dying->look();
                (void)co_await dying->flatten(1'000'000);
            },
            asio::detached);
        ASSERT_TRUE(run_until(io, [&] {
            old.poll();
            return !chain.mempool.empty();
        }));
    }
    chain.frozen.reset();
    venue = make_uniswap(io, tls, config);
    (void)run(io, venue->look());
    chain.wallet(me).weth = uni::test::Int(500'000'000'000'000'000);
    EXPECT_EQ(run(io, venue->flatten(1'000'000)), "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

TEST_F(UniswapVenue, CheckFindsMissingGasAndTooMuchMoney) {
    (void)run(io, venue->look());
    const auto eth = chain.wallet(me).eth;
    chain.wallet(me).eth = uni::test::Int(1'000'000'000'000); // 0.000001 ETH
    EXPECT_NE(error_of(io, venue->check()).find("gas"), std::string::npos);
    chain.wallet(me).eth = eth;
    chain.wallet(me).usdc = 50'000'000'000;
    EXPECT_NE(error_of(io, venue->check()).find("超过上限"), std::string::npos);
}

TEST_F(UniswapVenue, GuardClearsTheAccount) {
    expect_guard_clears(io, tls, std::move(venue), [&] {
        return chain.wallet(me).weth < uni::test::Int(100'000'000'000'000);
    });
}

} // namespace

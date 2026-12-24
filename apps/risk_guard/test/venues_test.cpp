// 三家的适配，对着各家的假交易所跑。两份 fake_exchange.hpp 同名，用相对路径区分。

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>

#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>
#include <sys/resource.h>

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

// 一个 Guard 带着一家真的适配，账户号是 7。析构之后 io 不能再用。
struct Guarded {
    Dir dir;
    asio::io_context& io;
    asio::ssl::context& tls;
    std::optional<Guard> guard;

    // symbols 里没有的品种，一有持仓就触发
    Guarded(asio::io_context& i, asio::ssl::context& t, std::unique_ptr<Venue> venue,
            std::set<std::string> symbols = {"没有这个品种"},
            std::chrono::milliseconds interval = 2ms)
        : io(i), tls(t) {
        Config c;
        c.state_dir = dir.str();
        c.port = 0;
        c.trader_port = 1;
        c.interval = interval;
        c.retry = 2ms;
        c.accounts.push_back({.id = 7,
                              .symbols = std::move(symbols),
                              .max_exposure = 1'000'000 * kMoneyOne,
                              .gateway = {}});
        std::vector<std::unique_ptr<Venue>> venues;
        venues.push_back(std::move(venue));
        guard.emplace(io, tls, std::move(c), std::move(venues), Marks{});
        guard->start();
    }
    ~Guarded() { io.stop(); }
    json state() const {
        return json::parse(http(io, tls, guard->port(), {.target = "/state"}).body)["accounts"][0];
    }
    unsigned command(const std::string& cmd) const {
        return static_cast<unsigned>(
            test::command(io, tls, guard->port(), dir.str(), cmd, "all").status);
    }
};

// 用一个 Guard 把真的适配跑完整一遍：越线 → 撤单 → 平仓 → 归零。io 之后不能再用。
void expect_guard_clears(asio::io_context& io, asio::ssl::context& tls,
                         std::unique_ptr<Venue> venue, const std::function<bool()>& flat) {
    Guarded g(io, tls, std::move(venue));
    ASSERT_TRUE(run_until(io, [&] { return flat(); }));
    ASSERT_TRUE(poll_until(io, [&] { return g.state()["positions"].empty(); }));
    EXPECT_TRUE(load_marks(g.dir / "state.json").at(7).tripped);
}

// 起一个协程不等它，结果放进返回的盒子里。
template <class T>
std::shared_ptr<std::optional<T>> spawn(asio::io_context& io, asio::awaitable<T> op) {
    auto out = std::make_shared<std::optional<T>>();
    asio::co_spawn(io, std::move(op), [out](std::exception_ptr e, T v) {
        if (e)
            std::rethrow_exception(e);
        *out = std::move(v);
    });
    return out;
}

// ---- 币安 ----

class BinanceVenue : public testing::Test {
protected:
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    bn::test::FakeExchange ex{io};
    std::unique_ptr<Venue> venue;
    int no_table = 0; // 前这么多次拉不到品种表
    bn::test::Reply broken{.status = 500};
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
            if (no_table > 0) {
                --no_table;
                return broken;
            }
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
                const std::int64_t had =
                    core::parse_fixed(p["positionAmt"].get<std::string>(), 4).value();
                const std::int64_t left = had + 10 * (o.side == "BUY" ? o.executed : -o.executed);
                EXPECT_LE(std::abs(left), std::abs(had));
                p["positionAmt"] = core::format_fixed(left, 4);
                if (left == 0)
                    continue;
            }
            rest.push_back(p);
        }
        ex.users[0].positions = rest;
    }
    View look() { return run(io, venue->look()); }
    Flattened flatten(std::int64_t band) { return run(io, venue->flatten(band)); }
    int tables() const { return ex.count("GET", "/fapi/v1/exchangeInfo"); }
    void open(const std::string& name, std::int64_t price = 100) {
        ex.orders.push_back({.account = 0,
                             .id = 9'000 + static_cast<std::int64_t>(ex.orders.size()),
                             .cl_id = "q" + std::to_string(ex.orders.size() + 1),
                             .symbol = name,
                             .side = "BUY",
                             .tif = "GTX",
                             .reduce_only = "false",
                             .price = price,
                             .qty = 10});
    }
};

TEST_F(BinanceVenue, SeesEverythingEvenWithoutTheSymbolTable) {
    no_table = 1'000;
    ex.users[0].positions = json::array({position("BTCUSDT", "-0.020", "45100.04", "-902.0008"),
                                         position("BTCUSDT_261225", "1", "45000", "45000"),
                                         position("ETHUSDT", "0.000", "2000", "0")});
    const View v = look();
    EXPECT_EQ(v.equity, 101'050'000'000);
    EXPECT_LT(std::abs(v.time_ns - core::utc_now_ns()), 5'000'000'000);
    ASSERT_EQ(v.positions.size(), 2u);
    EXPECT_EQ(v.positions[0].symbol, "BTCUSDT");
    EXPECT_EQ(v.positions[0].qty, "-0.02000000");
    EXPECT_EQ(v.positions[0].notional, 90'200'080'000);
    EXPECT_EQ(v.positions[1].symbol, "BTCUSDT_261225");
    // 平仓时才需要品种表，拉不到就说出来，一张单都不发
    const auto flatten_error = [&] {
        return error_of(io, [](Venue& on) -> asio::awaitable<void> {
            (void)co_await on.flatten(500'000);
        }(*venue));
    };
    EXPECT_NE(flatten_error().find("HTTP 500"), std::string::npos);
    EXPECT_NE(flatten_error().find("HTTP 500"), std::string::npos); // 原因不能变成「不在品种表里」
    EXPECT_EQ(ex.placed(), 0);
    EXPECT_NE(error_of(io, venue->check()), "");
}

// 锁着重启之后第一次平仓要先有品种表。拉不到一次，不能就一分钟发不出单，也不能怪到价格头上
TEST_F(BinanceVenue, FailedTableIsFetchedAgainSoon) {
    no_table = 2; // 平仓、核对各碰上一次
    ex.users[0].positions = json::array({position("ETHUSDT", "1.500", "2000.00", "3000")});
    Guarded g(io, tls, std::move(venue), {"BTCUSDT"}, 500ms); // 再短会撞上客户端的限频
    ASSERT_TRUE(run_until(io, [&] { return ex.users[0].positions.empty(); })); // 10 秒以内
    EXPECT_EQ(ex.orders.at(0).price, 199'000);                                 // 还是最窄的带
}

// 被限频了还一直问，会被封得更久
TEST_F(BinanceVenue, BannedTableIsLeftAloneUntilTheBanEnds) {
    no_table = 1'000;
    broken = {.status = 429, .body = "{}", .headers = {{"Retry-After", "2"}}};
    ex.users[0].positions = json::array({position("ETHUSDT", "1.500", "2000.00", "3000")});
    const auto start = std::chrono::steady_clock::now();
    Guarded g(io, tls, std::move(venue), {"BTCUSDT"}, 500ms);  // 再短会撞上客户端的限频
    ASSERT_TRUE(run_until(io, [&] { return tables() >= 3; })); // 每两次之间至少 2 秒
    EXPECT_GE(std::chrono::steady_clock::now() - start, 3'900ms);
    no_table = 0;
    ASSERT_TRUE(run_until(io, [&] { return ex.users[0].positions.empty(); }));
}

TEST_F(BinanceVenue, FlattensLongAndShortWithinTheBand) {
    ex.users[0].positions = json::array({position("BTCUSDT", "-0.020", "45100.04", "-902.0008"),
                                         position("ETHUSDT", "1.500", "2000.00", "3000"),
                                         position("BTCUSDT_261225", "1", "45000", "45000")});
    (void)look();
    const std::string why = flatten(500'000).why; // 0.5%
    // 交割合约平不了，要说出来，不能挡着别的
    EXPECT_NE(why.find("BTCUSDT_261225 平不了"), std::string::npos) << why;
    ASSERT_EQ(ex.orders.size(), 2u);
    // 买回：45100.04 × 1.005 = 45325.54，往上取到 0.1
    EXPECT_EQ(ex.orders[0].side, "BUY");
    EXPECT_EQ(ex.orders[0].price, 4'532'560);
    EXPECT_EQ(ex.orders[0].qty, 20);
    EXPECT_EQ(ex.orders[1].side, "SELL");
    EXPECT_EQ(ex.orders[1].price, 199'000);
    EXPECT_EQ(ex.orders[1].qty, 1'500);
    // 号段：最高位是 1
    EXPECT_GE(std::stoull(ex.orders[0].cl_id.substr(1)), 1ULL << 63);
    EXPECT_EQ(look().positions.size(), 1u);
    // 表里没有的品种，不能每平一次就拉一遍一兆多的表
    (void)flatten(500'000);
    EXPECT_EQ(tables(), 1);
}

// 交易所调过步长：老的挂单、持仓比现在的步长更细。看得见、撤得掉，持仓平到只剩零头
TEST_F(BinanceVenue, FinerThanTheCurrentStepIsStillHandled) {
    ASSERT_EQ(error_of(io, venue->check()), ""); // 先把品种表拉到
    open("BTCUSDT", 4'500'005);                  // 45000.05，现在的步长是 0.1
    open("ETHUSDT");
    ex.users[0].positions = json::array({position("BTCUSDT", "0.0205", "45000.00", "922.5"),
                                         position("ETHUSDT", "1.000", "2000.00", "2000")});
    run(io, venue->cancel_all(false));
    EXPECT_TRUE(std::ranges::none_of(ex.orders, &bn::test::FakeOrder::open));
    EXPECT_EQ(look().positions.size(), 2u);
    EXPECT_EQ(flatten(500'000).why, "");
    EXPECT_EQ(ex.orders.at(2).qty, 20);
    ASSERT_EQ(look().positions.size(), 1u);
    EXPECT_EQ(look().positions[0].qty, "0.00050000");
    EXPECT_NE(flatten(500'000).why.find("不到一个最小单位"), std::string::npos);
    EXPECT_EQ(ex.placed(), 2);
}

TEST_F(BinanceVenue, NoOrderWithoutAMarkPrice) {
    ex.users[0].positions = json::array(
        {position("BTCUSDT", "0.020", "0", "0"), position("ETHUSDT", "1.000", "2000.00", "2000")});
    (void)look();
    EXPECT_NE(flatten(500'000).why.find("BTCUSDT 没有标记价"), std::string::npos);
    ASSERT_EQ(ex.orders.size(), 1u);
    EXPECT_EQ(ex.orders[0].symbol, "ETHUSDT");
}

// 只有进了撮合、对手单不够的，才说得上要放宽价格
TEST_F(BinanceVenue, OnlyAnUnfilledOrderIsThin) {
    ex.users[0].positions = json::array({position("ETHUSDT", "1.000", "2000.00", "2000")});
    (void)look();
    const auto table_reply = ex.before;
    ex.before = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return bn::test::error(400, -1008, "Server is currently overloaded");
        return table_reply(r);
    };
    Flattened f = flatten(500'000);
    EXPECT_NE(f.why, "");
    EXPECT_FALSE(f.thin);
    ex.before = table_reply;
    ex.ioc_fills = false;
    EXPECT_TRUE(flatten(500'000).thin);
    // 应答丢了，查回来才知道没有成交：一样算
    ex.after = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return bn::test::Reply{.drop = true};
        return {};
    };
    f = flatten(500'000);
    EXPECT_NE(f.why, "");
    EXPECT_TRUE(f.thin);
    ex.ioc_fills = true;
    EXPECT_FALSE(flatten(500'000).thin);
}

TEST_F(BinanceVenue, BandNeverExceedsWhatTheExchangeAccepts) {
    ex.users[0].positions = json::array({position("BTCUSDT", "0.020", "45000.00", "900")});
    (void)look();
    (void)flatten(5'000'000); // 要 5%，币安这个品种只收 3% 以内
    ASSERT_EQ(ex.orders.size(), 1u);
    EXPECT_EQ(ex.orders[0].price, 4'378'500); // 45000 × (1 - 2.7%)
}

TEST_F(BinanceVenue, BigPositionIsSplitAcrossCalls) {
    table[0] = symbol("BTCUSDT", "0.10", "0.001", "0.015", "1.0300", "0.9700");
    ex.users[0].positions = json::array({position("BTCUSDT", "0.040", "45000.00", "1800")});
    for (const char* left : {"0.02500000", "0.01000000"}) {
        (void)look();
        const Flattened f = flatten(500'000);
        EXPECT_EQ(f.why, "");
        EXPECT_FALSE(f.thin); // 剩下是因为单子有上限，不是对手单不够
        EXPECT_EQ(look().positions.at(0).qty, left);
    }
    EXPECT_EQ(flatten(500'000).why, "");
    EXPECT_TRUE(look().positions.empty());
}

// 下单没有回音：查清楚之前不许再下单
TEST_F(BinanceVenue, UnknownOrderIsResolvedNotResent) {
    ex.users[0].positions = json::array({position("BTCUSDT", "0.020", "45000.00", "900"),
                                         position("ETHUSDT", "1.000", "2000.00", "2000")});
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
    const std::string why = flatten(500'000).why;
    EXPECT_NE(why.find("BTCUSDT"), std::string::npos) << why;
    EXPECT_EQ(ex.placed(), 2); // 每个品种一张，不清楚的没有重发，也没有挡着 ETH
    EXPECT_EQ(queries, 3);
    EXPECT_TRUE(look().positions.empty());
}

// 一直查不到：等过了请求的有效期才算有结论
TEST_F(BinanceVenue, LostOrderIsGivenUpOnlyAfterItExpires) {
    ex.users[0].positions = json::array({position("BTCUSDT", "0.020", "45000.00", "900")});
    (void)look();
    const auto table_reply = ex.before;
    ex.before = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return bn::test::Reply{.drop = true}; // 没收到
        return table_reply(r);
    };
    const auto start = std::chrono::steady_clock::now();
    const Flattened f = flatten(500'000);
    EXPECT_NE(f.why, "");
    EXPECT_FALSE(f.thin); // 没有证据说它进过撮合
    EXPECT_GE(std::chrono::steady_clock::now() - start, bn::kRecvWindow);
    EXPECT_EQ(ex.placed(), 1);
    EXPECT_EQ(look().positions.size(), 1u);
}

TEST_F(BinanceVenue, CancelsAllSymbolsAndConfirms) {
    open("BTCUSDT");
    open("BTCUSDT");
    open("ETHUSDT");
    run(io, venue->cancel_all(false));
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
    std::string why = error_of(io, venue->cancel_all(false));
    EXPECT_NE(why.find("BTCUSDT"), std::string::npos) << why;
    EXPECT_FALSE(ex.orders.back().open());
    // 中文名的品种客户端发不了，跳过它，说出来，别的照撤
    ex.before = nullptr;
    open("币安人生USDT");
    why = error_of(io, venue->cancel_all(false));
    EXPECT_NE(why.find("币安人生USDT 的代码不是字母和数字"), std::string::npos) << why;
    EXPECT_EQ(std::ranges::count_if(ex.orders, &bn::test::FakeOrder::open), 1);
}

// 人在平仓平到一半时解锁：回答 200 之后，一张新单都不能再发
TEST_F(BinanceVenue, ResetStopsBetweenOrders) {
    ex.users[0].positions = json::array({position("BTCUSDT", "0.020", "45000.00", "900"),
                                         position("ETHUSDT", "1.000", "2000.00", "2000"),
                                         position("XRPUSDT", "10.0", "0.5000", "5")});
    // 应答都压着，直到人解锁
    bool slow = true;
    ex.latency = [&](const bn::test::Req& r) { return r.method == "POST" && slow ? 200ms : 0ms; };
    Guarded g(io, tls, std::move(venue), {"BTCUSDT", "ETHUSDT", "XRPUSDT"});
    ASSERT_EQ(g.command("trip"), 200u);
    ASSERT_TRUE(run_until(io, [&] { return ex.placed() == 1; }));
    ASSERT_EQ(g.command("reset"), 200u);
    slow = false;
    const int looks = ex.count("GET", "/fapi/v3/account");
    ASSERT_TRUE(run_until(io, [&] { return ex.count("GET", "/fapi/v3/account") > looks + 10; }));
    EXPECT_EQ(ex.placed(), 1);
}

// 还在本地排队的那张也要拿回来，不能等额度恢复了、时钟对上了再冒出去
TEST_F(BinanceVenue, HaltTakesBackTheQueuedOrder) {
    ex.users[0].positions = json::array({position("ETHUSDT", "1.000", "2000.00", "2000")});
    (void)look();
    bool clock = true;
    const auto table_reply = ex.before;
    ex.before = [&](const bn::test::Req& r) -> std::optional<bn::test::Reply> {
        if (r.path == "/fapi/v1/time" && !clock)
            return bn::test::Reply{.status = 503};
        if (r.path == "/fapi/v1/exchangeInfo")
            clock = false; // 接下来建的下单客户端对不上时，签不了名，单子只能排着
        return table_reply(r);
    };
    const auto done = spawn(io, venue->flatten(500'000));
    ASSERT_TRUE(run_until(io, [&] {
        return !clock && ex.count("GET", "/fapi/v3/account") == 2 &&
               ex.count("GET", "/fapi/v1/time") >= 3;
    }));
    EXPECT_FALSE(done->has_value());
    venue->halt();
    ASSERT_TRUE(run_until(io, [&] { return done->has_value(); }));
    EXPECT_NE(done->value().why.find("已经解锁"), std::string::npos) << done->value().why;
    clock = true;
    const int times = ex.count("GET", "/fapi/v1/time");
    ASSERT_TRUE(run_until(io, [&] { return ex.count("GET", "/fapi/v1/time") > times; }));
    // 停手只管那一次，之后再触发照样能平。前面那张要是还在排着，这里就会是两张
    (void)look();
    EXPECT_EQ(flatten(500'000).why, "");
    EXPECT_EQ(ex.placed(), 1);
}

// 核对时品种表一直不回，不能耽误盯着账户，也不能耽误动手
TEST_F(BinanceVenue, StuckSymbolTableDoesNotDelayATrip) {
    no_table = 1;
    broken = {.hold = true};
    Guarded g(io, tls, std::move(venue), {"BTCUSDT"}, 100ms);
    ASSERT_TRUE(run_until(io, [&] { return tables() == 1; }));
    ex.users[0].positions = json::array({position("BTCUSDT", "0.020", "45000.00", "900")});
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(g.command("trip"), 200u);
    ASSERT_TRUE(run_until(io, [&] { return ex.users[0].positions.empty(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s); // 那个请求要 10 秒才超时
    // 核对自己也没有被平仓挤掉：超时了照样有结论，之后还会再核对
    ASSERT_TRUE(poll_until(io, [&] { return g.state()["check_error"] != "还没有核对过"; }));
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
    ex.users[0].positions = json::array({position("ETHUSDT", "-1.500", "2000.00", "-3000")});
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
    std::string left = "0"; // 平完之后还剩多少 BTC

    static evm::PrivateKey key(const std::string& name) {
        return evm::PrivateKey(evm::keccak256("quant-guard-test-" + name).be);
    }
    void make(std::chrono::nanoseconds list_every) {
        hl::Config c;
        c.client = {.api = ex.server.endpoint(), .mainnet = false};
        c.accounts.push_back({.account_id = 7,
                              .api_key = key("agent"),
                              .master = key("master").address(),
                              .leverage = 1});
        venue = make_hyperliquid(io, tls, std::move(c), {"BTC"},
                                 std::make_shared<hl::Throttle>(io, 1200), list_every);
    }
    void SetUp() override {
        user = evm::to_hex(key("master").address().bytes);
        ex.users[user];
        ex.agents[evm::to_hex(key("agent").address().bytes)] = user;
        ex.hook = [this](const hl::test::json& q) -> std::optional<hl::test::FakeExchange::Reply> {
            if (q["type"] != "order")
                return {};
            orders.push_back(q["orders"][0]);
            if (reject.empty()) {
                ex.users[user].positions = hl::test::json::array();
                if (left != "0")
                    ex.users[user].positions.push_back(hl::test::position("BTC", left, "0.0"));
                return {};
            }
            return hl::test::FakeExchange::Reply{.body = reject};
        };
        make(kHyperliquidListEvery);
    }
};

TEST_F(HyperliquidVenue, LooksAndFlattens) {
    ex.users[user].positions = json::array(
        {hl::test::position("BTC", "-0.01", "1.5"), hl::test::position("NEW", "7", "0.0")});
    const View v = run(io, venue->look());
    EXPECT_EQ(v.equity, 100'050'000'000);
    EXPECT_LT(std::abs(v.time_ns - core::utc_now_ns()), 5'000'000'000);
    ASSERT_EQ(v.positions.size(), 2u);
    EXPECT_EQ(v.positions[0].qty, "-0.01000");
    // 空头：0.01 × 46000.12345678 - 1.5（赚了，市值变小），均价按 1 位小数算
    EXPECT_NEAR(static_cast<double>(v.positions[0].notional), 458.5 * 1e8, 0.01 * 1e8);
    EXPECT_EQ(v.positions[1].symbol, "NEW"); // 表里没有，也要看得见
    EXPECT_EQ(v.positions[1].qty, "");

    ex.users[user].positions = json::array({hl::test::position("BTC", "-0.01", "1.5")});
    left = "-0.004"; // 对手单不够，只买回来一部分
    Flattened f = run(io, venue->flatten(1'000'000));
    EXPECT_EQ(f.why, "");
    EXPECT_TRUE(f.thin);
    left = "0";
    f = run(io, venue->flatten(1'000'000));
    EXPECT_EQ(f.why, "");
    EXPECT_FALSE(f.thin);
    ASSERT_EQ(orders.size(), 2u);
    EXPECT_EQ(orders[0]["p"], "46832"); // 卖一 46368 × 1.01，和 1% 的价格带对得上
    EXPECT_EQ(orders[0]["r"], true);
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 单子没有 cl_id，查不了。没成的那次，要等它的 5 秒有效期过去才能返回，上层才会再下
TEST_F(HyperliquidVenue, WaitsOutTheExpiryBeforeReturning) {
    ex.users[user].positions = json::array({hl::test::position("BTC", "0.01", "0.0")});
    reject = "<html>"; // 不知道成没成
    (void)run(io, venue->look());
    const auto start = std::chrono::steady_clock::now();
    const Flattened f = run(io, venue->flatten(500'000));
    EXPECT_NE(f.why, "");
    EXPECT_FALSE(f.thin); // 被拒、没有回音，和价格没有关系
    EXPECT_GE(std::chrono::steady_clock::now() - start, 5s);
    EXPECT_EQ(orders.size(), 1u);
    reject.clear();
    EXPECT_EQ(run(io, venue->flatten(500'000)).why, "");
    EXPECT_EQ(orders.size(), 2u);
}

// 一点没成交，交易所按报错给。这种要放宽价格带
TEST_F(HyperliquidVenue, NothingToMatchIsThin) {
    ex.users[user].positions = json::array({hl::test::position("BTC", "0.01", "0.0")});
    (void)run(io, venue->look());
    reject = R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"error":)"
             R"("Order could not immediately match against any resting orders. asset=0"}]}}})";
    const Flattened f = run(io, venue->flatten(500'000));
    EXPECT_NE(f.why, "");
    EXPECT_TRUE(f.thin);
}

// 平到一半解锁：后面的品种不再下单。客户端换过之后还能用
TEST_F(HyperliquidVenue, HaltStopsBetweenOrders) {
    ex.users[user].positions = json::array(
        {hl::test::position("ETH", "1", "0.0"), hl::test::position("BTC", "0.01", "0.0")});
    (void)run(io, venue->look());
    int books = 0;
    bool hold = true;
    ex.hold = [&](const hl::test::json& q) {
        books += q["type"] == "l2Book" && q["coin"] == "ETH"; // 从后往前平，它是第二个
        return hold && q["type"] == "l2Book" && q["coin"] == "ETH";
    };
    venue->halt(); // 没在平仓，什么都不做
    const auto done = spawn(io, venue->flatten(500'000));
    ASSERT_TRUE(run_until(io, [&] { return books > 0; }));
    EXPECT_EQ(orders.size(), 1u);
    venue->halt();
    hold = false;
    ASSERT_TRUE(run_until(io, [&] { return done->has_value(); }));
    EXPECT_NE(done->value().why.find("已经解锁"), std::string::npos) << done->value().why;
    EXPECT_EQ(orders.size(), 1u);
    ex.users[user].positions = json::array({hl::test::position("ETH", "1", "0.0")});
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    EXPECT_EQ(run(io, venue->flatten(500'000)).why, "");
    EXPECT_EQ(orders.size(), 2u);
}

// 列一次挂单要 20 权重。锁着又没事的账户每轮都列，会拖慢共用额度的别的账户
TEST_F(HyperliquidVenue, SettledAccountListsOrdersLessOften) {
    const auto listed = [&] {
        return std::ranges::count_if(ex.infos,
                                     [](const auto& q) { return q["type"] == "openOrders"; });
    };
    run(io, venue->cancel_all(false));
    EXPECT_EQ(listed(), 1);
    run(io, venue->cancel_all(true));
    EXPECT_EQ(listed(), 1);
    run(io, venue->cancel_all(false)); // 刚触发，或者又冒出了持仓：马上就要查
    EXPECT_EQ(listed(), 2);
    make(100ms); // 间隔到了，没事也要再查一次：trader 可能还活着，还在挂单
    run(io, venue->cancel_all(false));
    const auto start = std::chrono::steady_clock::now();
    while (listed() < 4 && std::chrono::steady_clock::now() - start < 10s)
        run(io, venue->cancel_all(true));
    EXPECT_EQ(listed(), 4);
}

// 核对卡住了，查账户照样走
TEST_F(HyperliquidVenue, StuckCheckDoesNotDelayLooking) {
    ex.hold = [](const hl::test::json& q) { return q["type"] == "userRole"; };
    bool asked = false;
    ex.hook = [&](const hl::test::json& q) -> std::optional<hl::test::FakeExchange::Reply> {
        asked = asked || q["type"] == "meta";
        return {};
    };
    asio::co_spawn(io, venue->check(), asio::detached);
    ASSERT_TRUE(run_until(io, [&] { return asked; }));
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 3; ++i)
        EXPECT_TRUE(run(io, venue->look()).positions.empty());
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s); // 卡住的那个 10 秒才超时
}

TEST_F(HyperliquidVenue, CancelAndCheck) {
    ex.users[user].orders.push_back(
        {{"order", {{"coin", "BTC"}, {"oid", 5}, {"sz", "1"}}}, {"status", "open"}});
    run(io, venue->cancel_all(false));
    EXPECT_EQ(ex.users[user].orders[0]["status"], "canceled");
    EXPECT_EQ(error_of(io, venue->check()), "");
    ex.agents.clear(); // API 钱包过期，或者被新的顶掉了
    EXPECT_NE(error_of(io, venue->check()), "");
}

TEST_F(HyperliquidVenue, GuardClearsTheAccount) {
    ex.users[user].positions = json::array({hl::test::position("BTC", "0.01", "0.0")});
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
    Flattened flatten(std::int64_t band) { return run(io, venue->flatten(band)); }
};

TEST_F(UniswapVenue, SellsEverythingAndIgnoresDust) {
    const View before = run(io, venue->look());
    ASSERT_EQ(before.positions.size(), 1u);
    EXPECT_EQ(before.positions[0].qty, "1.0000");
    EXPECT_LT(std::abs(before.time_ns - core::utc_now_ns()), 60'000'000'000);
    EXPECT_EQ(before.equity, 5'000 * kMoneyOne + before.positions[0].notional);
    EXPECT_EQ(error_of(io, venue->check()), "");

    EXPECT_EQ(flatten(1'000'000).why, "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
    chain.wallet(me).weth = uni::test::Int(90'000'000'000'000); // 0.00009，不到最小的一格
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
    EXPECT_EQ(flatten(1'000'000).why, "");
}

TEST_F(UniswapVenue, SaysWhyNothingWasSold) {
    (void)run(io, venue->look());
    chain.simulated_revert = "Too little received";
    Flattened f = flatten(10'000);
    EXPECT_NE(f.why, "");
    EXPECT_TRUE(f.thin); // 价格带以内卖不掉，要放宽
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    chain.simulated_revert = "STF";
    f = flatten(10'000);
    EXPECT_NE(f.why, "");
    EXPECT_FALSE(f.thin); // 不是价格的问题
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    chain.simulated_revert.clear();
    EXPECT_EQ(flatten(1'000'000).why, "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 卖掉了，但是结果没写进流水（盘刚好满了）。盘好了要自己接着干，不能等人来重启
TEST_F(UniswapVenue, RecoversAfterTheDiskWasFull) {
    (void)run(io, venue->look());
    std::string path;
    for (const auto& f : std::filesystem::directory_iterator(dir.str()))
        if (f.path().extension() == ".jsonl")
            path = f.path().string();
    // 兑换那笔一记下来，后面就都写不进去了。超过大小上限会来信号，不理它，写就返回错误
    const auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit old{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &old), 0);
    chain.frozen.reset();
    const auto done = spawn(io, venue->flatten(1'000'000));
    ASSERT_TRUE(run_until(
        io, [&] { return app::read_all(path).find(R"("approve":false)") != std::string::npos; }));
    rlimit full = old;
    full.rlim_cur = std::filesystem::file_size(path);
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &full), 0);
    const bool finished = run_until(io, [&] { return done->has_value(); });
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &old), 0);
    std::signal(SIGXFSZ, old_handler);
    // 日志要是正写进文件，刚才也写失败了。Mac 上 stderr 出过一次错就不再写，后面的测试看不到日志
    std::clearerr(stderr);
    ASSERT_TRUE(finished);
    EXPECT_EQ(app::read_all(path).find(R"("type":"end")"), std::string::npos);

    chain.wallet(me).weth = uni::test::Int(500'000'000'000'000'000);
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    EXPECT_EQ(flatten(1'000'000).why, "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 流水写坏了（半行截不掉），客户端要重新打开文件才肯再发。没发出去就重开一次
TEST_F(UniswapVenue, ReopensTheJournalAfterARejection) {
    (void)run(io, venue->look());
    const auto files = [&] {
        namespace fs = std::filesystem;
        return std::distance(fs::directory_iterator(dir.str()), fs::directory_iterator());
    };
    ASSERT_EQ(files(), 1);
    for (const auto& f : std::filesystem::directory_iterator(dir.str()))
        std::filesystem::remove(f); // 旧的客户端还拿着它。重新打开的话，会建一个新的
    chain.simulated_revert = "STF";
    EXPECT_NE(flatten(1'000'000).why, "");
    chain.simulated_revert.clear();
    EXPECT_EQ(run(io, venue->look()).positions.size(), 1u);
    EXPECT_EQ(files(), 1);
    EXPECT_EQ(flatten(1'000'000).why, "");
    EXPECT_TRUE(run(io, venue->look()).positions.empty());
}

// 解锁时授权那笔已经发了，兑换还没签名：兑换不能再发。这时候核对也照样能做
TEST_F(UniswapVenue, HaltStopsBeforeTheSwapIsSigned) {
    (void)run(io, venue->look());
    venue->halt(); // 没在平仓，什么都不做
    chain.frozen = me;
    const auto done = spawn(io, venue->flatten(1'000'000));
    ASSERT_TRUE(run_until(io, [&] { return !chain.mempool.empty(); }));
    EXPECT_EQ(error_of(io, venue->check()), "");
    venue->halt();
    chain.frozen.reset();
    ASSERT_TRUE(run_until(io, [&] { return done->has_value(); }));
    EXPECT_NE(done->value().why, "");
    EXPECT_EQ(chain.wallet(me).weth, uni::test::Int(1'000'000'000'000'000'000));
    (void)run(io, venue->look());
    EXPECT_EQ(flatten(1'000'000).why, "");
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
    EXPECT_EQ(flatten(1'000'000).why, "");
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

// 端到端：真的币安网关，接本机的假币安。

#include <algorithm>
#include <cstdint>

#include "live_world.hpp"

#include "libs/venues/binance/test/fake_exchange.hpp"
#include "venue_config.hpp"

using namespace quant;
using namespace quant::trader;
using namespace quant::trader::test;
using venues::binance::test::FakeExchange;
using venues::binance::test::FakeOrder;
using venues::binance::test::Reply;
using venues::binance::test::Req;

namespace {

struct BinanceWorld : LiveWorld {
    explicit BinanceWorld(const fs::path& where = {}) : LiveWorld(where) {
        config["venues"][0] = {{"name", "binance_um"},
                               {"gateway", "binance"},
                               {"instruments", {1, 2}},
                               {"options", {{"network", "testnet"}}}};
        config["accounts"] = {
            {{"account_id", 101},
             {"venue", "binance_um"},
             {"mode", "live"},
             {"gateway", {{"credentials_file", root / "binance.json"}, {"leverage", 5}}}}};
        secret("binance.json", {{"api_key", "keyAAAA1111"}, {"secret", "secretAAAA1111"}});
        factory = [this](const VenueSettings& s, venues::MarketConfig m,
                         const std::vector<LiveAccount>& live, const Clock&) {
            auto c = app::binance_config(s.options, std::move(m), live);
            c.rest = c.stream = c.ws_api = {.host = "127.0.0.1", .port = port, .tls = false};
            return venues::binance::make_gateway(std::move(c));
        };
    }
};

class LiveBinance : public ::testing::Test {
protected:
    std::optional<BinanceWorld> w; // 先造后拆：交易所用着它的事件循环
    std::optional<FakeExchange> ex;
    std::int64_t next_funding = 0, last_bar = 0;

    // 交易所的钟：离下一个整 unit 还有 left。
    void before_the(std::int64_t unit, std::int64_t left) {
        const std::int64_t now = LiveWorld::now_clear_of_the_minute();
        ex->skew_ns = (now / unit + 1) * unit - left - now;
    }
    std::int64_t venue_now() const { return core::utc_now_ns() + ex->skew_ns; }

    void SetUp() override { build(); }
    void build(const fs::path& where = {}) {
        ex.reset(); // 它用着 w 的事件循环，先拆它
        w.emplace(where);
        ex.emplace(w->io);
        w->port = ex->endpoint().port;
        ex->users[0].wallet = "10000.00000000";
        ex->users[0].book.emplace();
        before_the(kMinuteNs, 4 * kSecondNs);
        next_funding = (venue_now() / kHourNs + 5) * kHourNs;
        last_bar = venue_now() / kMinuteNs * kMinuteNs - kMinuteNs;
        w->feed = [this] {
            const std::int64_t now = venue_now();
            for (const char* s : {"BTCUSDT", "ETHUSDT"}) {
                ex->push_bbo(s, "1000.00", "1000.10");
                ex->push_mark(s, now / 1'000'000,
                              (now >= next_funding ? next_funding + 8 * kHourNs : next_funding) /
                                  1'000'000);
            }
            for (; last_bar + 2 * kMinuteNs <= now; last_bar += kMinuteNs)
                for (std::uint32_t id : {1u, 2u})
                    ex->push_bar(id, last_bar + kMinuteNs);
        };
    }
    void strategy(const std::vector<std::uint8_t>& wasm) {
        w->strategy(3, 101, wasm, {1}, true, core::utc_now_ns() + kDay);
    }
    FakeOrder* open_order() {
        for (auto& o : ex->orders)
            if (o.open())
                return &o;
        return nullptr;
    }
    void fill_open() {
        if (FakeOrder* o = open_order())
            ex->fill(*o, o->qty - o->executed);
    }
    // 到目标了。目标是权益的一半，扣掉手续费、按标记价折算以后不会正好是 5 个。
    bool there() {
        const auto n = ex->position(0, "BTCUSDT");
        return !open_order() && n >= 4990 && n <= 5000;
    }
    std::string held() const { return format_fixed(ex->position(0, "BTCUSDT"), 3); }
    int snapshots() const { return ex->count("GET", "/fapi/v3/positionRisk"); }
};

} // namespace

// 主链路，用真的种子策略。交易所的钟在整点前几秒：历史补完、预热好，下一根收盘线就是整点那根。
// 整点也是资金费的结算时刻，策略要等到刚结的费率才被调用。
TEST_F(LiveBinance, SeedStrategyTradesAndReconciles) {
    before_the(kHourNs, 12 * kSecondNs);
    const std::int64_t hour = (venue_now() / kHourNs + 1) * kHourNs;
    last_bar = hour - 2 * kMinuteNs;
    next_funding = hour;
    w->feed = [this, hour, usual = w->feed] {
        if (ex->funding.empty() && venue_now() >= hour + kSecondNs) // 结算完过一会儿才查得到
            ex->funding.push_back({{"symbol", "BTCUSDT"},
                                   {"fundingTime", hour / 1'000'000 + 3},
                                   {"fundingRate", "0.00025000"},
                                   {"markPrice", "1000.00"}});
        usual();
    };
    // 上一次运行留下的：0.5 个 BTC，和一张还挂着的单
    ex->users[0].book->emplace("BTCUSDT", 500);
    ex->orders.push_back({.account = 0,
                          .id = 77,
                          .cl_id = "123456789",
                          .symbol = "BTCUSDT",
                          .side = "BUY",
                          .tif = "GTX",
                          .reduce_only = "false",
                          .price = 99'000,
                          .qty = 100});
    w->config["history_minutes"] = 169 * 60 + 60;
    const auto seed = bytes_of(QUANT_SEED_WASM);
    strategy(seed);
    w->start();
    w->recovered();
    EXPECT_EQ(ex->orders[0].status, "CANCELED");
    EXPECT_EQ(w->position(101), "0.500");
    EXPECT_EQ(ex->placed(), 0); // 没有目标之前不许下单

    w->until([&] { return open_order() != nullptr; }, "整点的目标变成一张挂单");
    const std::string first = open_order()->cl_id;
    EXPECT_GE(venue_now(), hour);
    EXPECT_EQ(open_order()->tif, "GTX");
    const std::int64_t part = open_order()->qty / 3;
    ex->fill(*open_order(), part);
    w->until([&] { return w->position(101) == held(); }, "第一笔成交");
    for (auto& o : ex->orders)
        if (o.cl_id == first && o.open())
            ex->fill(o, o.qty - o.executed);
    w->until([&] { return !open_order() && w->position(101) == held(); }, "剩下的成交");
    EXPECT_NE(held(), "0.500");

    // 私有推送断一次：恢复以后马上对账，不用等 30 秒
    const int before = snapshots();
    ex->kill("/private");
    w->until([&] { return snapshots() > before; }, "恢复以后要快照");
    w->reconciled(held());

    ASSERT_EQ(w->cmd("flatten", "account:101").status, 200u);
    w->until([&] { return ex->position(0, "BTCUSDT") == 0 && w->position(101) == "0.000"; },
             "平仓");
    EXPECT_EQ(ex->orders.back().tif, "IOC");
    EXPECT_EQ(ex->orders.back().reduce_only, "true");
    w->stop();

    EXPECT_EQ(w->filled(), -500); // 一开始就有的 0.5 个也平掉了
    EXPECT_EQ(w->results("fill").size(), ex->trades.size());
    const auto last = w->calls().back(); // 整点那一次调用
    EXPECT_EQ(last.head.now_ns / kHourNs, hour / kHourNs);
    EXPECT_TRUE(w->events("funding_late").empty());
    double rate = 0;
    for (const auto& c : w->calls())
        if (c.head.now_ns == hour)
            rate = c.bars.at(0).funding_rate;
    EXPECT_EQ(rate, 0.00025);
    EXPECT_TRUE(w->events("short_history").empty());
    EXPECT_GT(w->check_replays(), 0u);
}

// 挂着单时整个交易所连不上，断线期间那张单成交了一部分。恢复以后持仓要补上，单子接着管。
TEST_F(LiveBinance, FillsDuringAnOutageAreRecovered) {
    strategy(constant_strategy(0.5));
    w->start();
    w->until([&] { return open_order() != nullptr; }, "挂单");
    w->until(
        [&] {
            return w->metric_of("quant_trader_orders_total{account=\"101\","
                                "strategy=\"3\"}") >= 1;
        },
        "下单计数");
    ex->before = [](const Req&) -> std::optional<Reply> { return Reply{.drop = true}; };
    ex->refuse_user_stream = true;
    ex->kill("");
    w->until([&] { return w->account(101)["state"] == "unavailable"; }, "发现断线");
    const int placed = ex->placed();
    ASSERT_NE(open_order(), nullptr);
    ex->fill(*open_order(), 1000);
    w->pump(std::chrono::seconds(1));
    EXPECT_EQ(ex->placed(), placed); // 断着的时候什么都不发
    EXPECT_EQ(w->position(101), "0.000");

    ex->before = {};
    ex->refuse_user_stream = false;
    w->until([&] { return w->account(101)["state"] == "active"; }, "恢复");
    w->until([&] { return w->position(101) == held(); }, "补上断线期间的成交");
    // 剩下的继续：每次来一张挂单就成交，直到到位
    w->until(
        [&] {
            fill_open();
            return there();
        },
        "到位");
    w->reconciled(held());
    EXPECT_EQ(w->events("circuit").back()["detail"]["to"], "active");
    w->stop();
    EXPECT_EQ(w->filled(), ex->position(0, "BTCUSDT"));
    w->check_replays();
}

// 进程被杀时有一张挂单，成交了一部分；死了以后又成交了一部分。起来以后先撤单，
// 再按交易所的持仓接管，补足剩下的。
TEST_F(LiveBinance, KilledWithARestingOrder) {
    const fs::path dir = child_dir("live_binance");
    build(dir);
    w->keep = false;
    strategy(constant_strategy(0.5));
    const pid_t child = start_live_child("Binance", *w);
    w->until([&] { return open_order() != nullptr; }, "子进程挂单");
    ex->fill(*open_order(), 700);
    w->until([&] { return w->filled() == 700; }, "子进程把成交记进结果文件");
    kill_child(child);
    ex->fill(*open_order(), 900);
    const std::string old = open_order()->cl_id;
    // 等死的那个进程的连接都断开
    w->until([&] { return ex->streams("/private") == 0; }, "旧连接断开");

    before_the(kMinuteNs, 4 * kSecondNs);
    w->start();
    w->recovered();
    EXPECT_EQ(ex->find(old).status, "CANCELED");
    EXPECT_EQ(w->position(101), "1.600");
    w->until(
        [&] {
            fill_open();
            return there();
        },
        "补足剩下的");
    w->until([&] { return w->position(101) == held(); }, "持仓");
    w->stop();
    std::set<std::string> ids;
    for (const auto& o : ex->orders)
        EXPECT_TRUE(ids.insert(o.cl_id).second) << "订单号重复 " << o.cl_id;
    ASSERT_EQ(w->core_logs().size(), 2u);
    w->check_replays();
}

// 正常退出：撤掉挂单，等到交易所确认，不平仓。
TEST_F(LiveBinance, StopCancelsTheRestingOrder) {
    strategy(constant_strategy(0.5));
    w->start();
    w->until([&] { return open_order() != nullptr; }, "挂单");
    ex->fill(*open_order(), 1000);
    w->until([&] { return w->position(101) == "1.000"; }, "成交一部分");
    EXPECT_LT(w->stop(), std::chrono::seconds(4)); // 等到了回报，不是等满 5 秒
    EXPECT_EQ(open_order(), nullptr);
    EXPECT_EQ(ex->position(0, "BTCUSDT"), 1000);
    w->check_replays();
}

TEST_F(LiveBinance, SettledFundingAcrossThreeStarts) {
    w->feed = [this, usual = w->feed] {
        next_funding = (venue_now() / kHourNs + 1) * kHourNs;
        usual();
    };
    w->settled_funding_across_three_starts(
        {.name = "binance_um",
         .held = 5'000,
         .value = notional(100'123, 2, 5'000, 3),
         .strategy = constant_strategy(0.5),
         .clock =
             [&](std::int64_t at) {
                 ex->skew_ns = at - core::utc_now_ns();
                 if (!w->trader) // 启动前已经收盘的由 REST 给
                     last_bar = at - at % kMinuteNs - kMinuteNs;
             },
         .settle =
             [&](std::int64_t hour, std::int64_t rate) {
                 ex->settle_funding("BTCUSDT", hour / 1'000'000, rate);
             },
         .asked =
             [&] {
                 return std::ranges::count_if(ex->log, [](const Req& r) {
                     return r.path == "/fapi/v1/fundingRate" && r.get("symbol") == "BTCUSDT";
                 });
             }});
}

TEST(LiveChild, Binance) {
    const char* dir = std::getenv("QUANT_TRADER_CHILD_DIR");
    if (!dir)
        GTEST_SKIP() << "只在 KilledWithARestingOrder 里用";
    BinanceWorld w(dir);
    run_until_killed(w);
}

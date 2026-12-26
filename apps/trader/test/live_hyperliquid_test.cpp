// 端到端：真的 Hyperliquid 网关，接本机的假交易所。
//
// 种子策略要 168 根小时线，Hyperliquid 只留最近 5000 根分钟线，跑不起来，所以这里用测试策略。

#include <cstdint>
#include <map>
#include <optional>

#include "live_world.hpp"

#include "libs/venues/hyperliquid/test/fake_exchange.hpp"
#include "venue_config.hpp"

using namespace quant;
using namespace quant::trader;
using namespace quant::trader::test;
using venues::hyperliquid::test::FakeExchange;
using Orders = nlohmann::ordered_json;

namespace {

constexpr std::uint32_t kBtc = 4;

// 现场算出来的，没有对应任何真钱包
evm::PrivateKey test_key(const std::string& name) {
    return evm::PrivateKey(evm::keccak256("quant-trader-test-" + name).be);
}
std::string address(const std::string& name) {
    return evm::to_hex(test_key(name).address().bytes);
}

struct HyperliquidWorld : LiveWorld {
    explicit HyperliquidWorld(const fs::path& where = {}) : LiveWorld(where) {
        instrument_ = kBtc;
        put(root / "refdata.json", json{{"instruments",
                                         {{{"id", kBtc},
                                           {"venue", "hyperliquid"},
                                           {"kind", "perp"},
                                           {"symbol", "BTC"},
                                           {"price_exp", 1},
                                           {"qty_exp", 5},
                                           // 真的是 1。故意写小：像是价格刚跨过 10 的幂，
                                           // refdata 还没更新
                                           {"tick", "0.1"},
                                           {"lot", "0.00001"},
                                           {"min_notional", "10"},
                                           {"maker_fee", "0.00015"},
                                           {"taker_fee", "0.00045"},
                                           {"slippage", "0"}}}}}
                                       .dump());
        config["venues"][0] = {{"name", "hyperliquid"},
                               {"gateway", "hyperliquid"},
                               {"instruments", json::array({kBtc})},
                               {"options", {{"network", "testnet"}}}};
        config["accounts"] = {{{"account_id", 101},
                               {"venue", "hyperliquid"},
                               {"mode", "live"},
                               {"gateway",
                                {{"credentials_file", root / "hyperliquid.json"},
                                 {"master", address("master")},
                                 {"leverage", 3}}}}};
        secret("hyperliquid.json",
               {{"private_key", evm::to_hex(evm::keccak256("quant-trader-test-api").be)}});
        factory = [this](const VenueSettings& s, venues::MarketConfig m,
                         const std::vector<LiveAccount>& live, const Clock&) {
            auto c = app::hyperliquid_config(s.options, std::move(m), live);
            c.client.api = {.host = "127.0.0.1", .port = port, .tls = false};
            return venues::hyperliquid::make_gateway(std::move(c));
        };
    }
};

class LiveHyperliquid : public ::testing::Test {
protected:
    std::optional<HyperliquidWorld> w;
    std::optional<FakeExchange> ex; // 用着 w 的事件循环，要先拆
    const std::string user = address("master");
    std::int64_t skew_ms = 0;

    // 交易所的钟：离下一个整分钟还有 4 秒。
    void near_the_minute() {
        const std::int64_t now = LiveWorld::now_clear_of_the_minute() / 1'000'000;
        skew_ms = (now / 60'000 + 1) * 60'000 - 4'000 - now;
    }
    void SetUp() override { build(); }
    void build(const fs::path& where = {}) {
        ex.reset();
        w.emplace(where);
        ex.emplace(w->io);
        w->port = ex->server.endpoint().port;
        ex->agents[address("api")] = user;
        ex->users[user].equity = "10000.0";
        ex->users[user].book = 0;
        near_the_minute();
        w->feed = [this] {
            ex->chain_ms = core::utc_now_ns() / 1'000'000 + skew_ms;
            ex->bbo();
            ex->ctx();
            const std::int64_t minute = ex->chain_ms / 60'000 * 60'000;
            ex->push("candle", "BTC", ex->candle("BTC", minute, "0.2"));
        };
        w->feed();
        w->strategy(3, 101, constant_strategy(0.1, kBtc), {kBtc}, true, core::utc_now_ns() + kDay);
    }
    Orders* open_order() {
        for (auto& o : ex->users[user].orders)
            if (o["status"] == "open")
                return &o;
        return nullptr;
    }
    static std::string id_of(const Orders& o) { return o["order"]["cloid"]; }
    static std::int64_t left(const Orders& o) {
        return *parse_fixed(o["order"]["sz"].get<std::string>(), 5);
    }
    void fill(std::int64_t qty) { ex->fill(user, id_of(*open_order()), format_fixed(qty, 5)); }
    std::int64_t position() const { return ex->held(user); }
    std::string held() const { return format_fixed(position(), 5); }
    // 目标是权益的十分之一：1000 美元，按 46367.5 算是 0.02156
    bool there() { return !open_order() && position() >= 2'150 && position() <= 2'157; }
    void fill_until_there() {
        w->until(
            [&] {
                if (open_order())
                    fill(left(*open_order()));
                return there();
            },
            "到位", std::chrono::seconds(90));
        w->until([&] { return w->position(101, kBtc) == held(); }, "持仓");
    }
    int asked(const std::string& type) const {
        return static_cast<int>(
            std::ranges::count_if(ex->infos, [&](const auto& q) { return q["type"] == type; }));
    }
};

} // namespace

TEST_F(LiveHyperliquid, RecoversTradesReconcilesAndFlattens) {
    // 上一次运行留下的：0.01 个 BTC，和一张还挂着的单
    ex->users[user].book = 1'000;
    ex->users[user].orders.push_back({{"order",
                                       {{"coin", "BTC"},
                                        {"side", "B"},
                                        {"limitPx", "46000.0"},
                                        {"sz", "0.001"},
                                        {"oid", 77},
                                        {"timestamp", ex->chain_ms},
                                        {"origSz", "0.001"},
                                        {"reduceOnly", false},
                                        {"cloid", "0x0000000000000000000000000000004d"}}},
                                      {"status", "open"},
                                      {"statusTimestamp", ex->chain_ms}});
    const std::int64_t live = (ex->chain_ms / 60'000 + 1) * kMinuteNs; // 第一根实时线的收盘
    w->start();
    w->recovered();
    EXPECT_EQ(ex->users[user].orders[0]["status"], "canceled");
    EXPECT_EQ(w->position(101, kBtc), "0.01000");

    w->until([&] { return open_order() != nullptr; }, "挂单");
    EXPECT_GE(ex->count("scheduleCancel"), 1); // 先设好死人开关，才许挂单
    fill(300);
    w->until([&] { return w->position(101, kBtc) == held(); }, "第一笔成交");
    fill_until_there();

    // 账户的推送断一次：恢复以后马上对账
    const int before = asked("clearinghouseState");
    ex->drop("userFills", user);
    w->until([&] { return asked("clearinghouseState") > before; }, "恢复以后要快照");
    w->reconciled(held());

    ASSERT_EQ(w->cmd("flatten", "account:101").status, 200u);
    w->until([&] { return position() == 0 && w->position(101, kBtc) == "0.00000"; }, "平仓");
    EXPECT_EQ(ex->users[user].orders.back()["order"]["reduceOnly"], true);
    w->stop();
    EXPECT_EQ(w->filled(), -1'000); // 一开始就有的 0.01 个也平掉了
    EXPECT_EQ(w->results("fill").size(), ex->users[user].fills.size());
    w->warmed_up(live, 40'000, 50'000);
    EXPECT_GT(w->check_replays(), 0u);
}

TEST_F(LiveHyperliquid, FillsDuringAnOutageAreRecovered) {
    w->start();
    w->until([&] { return open_order() != nullptr; }, "挂单");
    w->until(
        [&] {
            return w->metric_of("quant_gateway_order_round_trip_seconds_count{"
                                "venue=\"hyperliquid\"}") >= 1;
        },
        "下单的回答");
    ex->hook = [](const auto&) { return FakeExchange::Reply{.drop = true}; };
    ex->deny = [](const std::string&) { return true; };
    ex->drop("userFills", user);
    ex->drop("bbo", "BTC");
    w->until([&] { return w->account(101)["state"] == "unavailable"; }, "发现断线");
    const int placed = ex->count("order");
    ASSERT_NE(open_order(), nullptr);
    fill(500);
    w->pump(std::chrono::seconds(1));
    EXPECT_EQ(ex->count("order"), placed); // 断着的时候什么都不发
    EXPECT_EQ(w->position(101, kBtc), "0.00000");

    ex->hook = {};
    ex->deny = {};
    near_the_minute();
    w->until([&] { return w->account(101)["state"] == "active"; }, "恢复");
    w->until([&] { return w->position(101, kBtc) == held(); }, "补上断线期间的成交");
    fill_until_there();
    w->reconciled(held());
    w->stop();
    EXPECT_EQ(w->filled(), position());
    w->check_replays();
}

TEST_F(LiveHyperliquid, KilledWithARestingOrder) {
    build(child_dir("live_hyperliquid"));
    w->keep = false;
    const pid_t child = start_live_child("Hyperliquid", *w);
    w->until([&] { return open_order() != nullptr; }, "子进程挂单");
    fill(300);
    w->until([&] { return w->filled() == 300; }, "子进程把成交记进结果文件");
    kill_child(child);
    fill(400);
    const std::string old = id_of(*open_order());
    w->until([&] { return ex->subscribed("userFills", user) == 0; }, "旧连接断开");

    near_the_minute();
    w->start();
    w->recovered();
    EXPECT_EQ((*ex->order(user, old))["status"], "canceled");
    EXPECT_EQ(w->position(101, kBtc), "0.00700");
    fill_until_there();
    w->stop();
    std::set<std::string> ids;
    for (const auto& o : ex->users[user].orders)
        EXPECT_TRUE(ids.insert(id_of(o)).second) << "订单号重复 " << id_of(o);
    ASSERT_EQ(w->core_logs().size(), 2u);
    w->check_replays();
}

TEST_F(LiveHyperliquid, StopCancelsTheRestingOrder) {
    w->start();
    w->until([&] { return open_order() != nullptr; }, "挂单");
    fill(500);
    w->until([&] { return w->position(101, kBtc) == "0.00500"; }, "成交一部分");
    EXPECT_LT(w->stop(), std::chrono::seconds(4)); // 等到了回报，不是等满 5 秒
    EXPECT_EQ(open_order(), nullptr);
    EXPECT_EQ(position(), 500);
    w->check_replays();
}

TEST_F(LiveHyperliquid, SettledFundingAcrossThreeStarts) {
    std::map<std::int64_t, std::int64_t> settled; // 毫秒 → 费率
    ex->hook = [&](const auto& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "fundingHistory")
            return {};
        json rows = json::array();
        for (auto it = settled.lower_bound(q["startTime"].template get<std::int64_t>());
             it != settled.end(); ++it)
            rows.push_back({{"coin", "BTC"},
                            {"fundingRate", format_fixed(it->second, kMoneyExp)},
                            {"premium", "0.0"},
                            {"time", it->first + 43}});
        return FakeExchange::Reply{.body = rows.dump()};
    };
    w->settled_funding_across_three_starts(
        {.name = "hyperliquid",
         .held = 10'000,
         .value = notional(FakeExchange::kMark, 1, 10'000, 5),
         .strategy = constant_strategy(0.5, kBtc),
         .clock =
             [&](std::int64_t at) {
                 skew_ms = (at - core::utc_now_ns()) / 1'000'000;
                 w->feed();
             },
         .settle = [&](std::int64_t hour, std::int64_t rate) { settled[hour / 1'000'000] = rate; },
         .asked = [&] { return asked("fundingHistory"); }});
}

TEST(LiveChild, Hyperliquid) {
    const char* dir = std::getenv("QUANT_TRADER_CHILD_DIR");
    if (!dir)
        GTEST_SKIP() << "只在 KilledWithARestingOrder 里用";
    HyperliquidWorld w(dir);
    run_until_killed(w);
}

// 端到端：真的 Uniswap 网关，接本机的假链。交易是真的签名、真的在假链上执行。
//
// 种子策略要一周的分钟线，按区块从链上补太慢，所以这里用测试策略。
// 链的时间最多只许比本机快 15 秒，没法像另外两家那样拨钟，每条测试都要真等下一个整分钟。

#include "live_world.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

#include "libs/venues/uniswap_v3/test/fake_chain.hpp"
#include "venue_config.hpp"

using namespace quant;
using namespace quant::trader;
using namespace quant::trader::test;
using venues::uniswap_v3::test::FakeChain;
using venues::uniswap_v3::test::FakeNode;
using venues::uniswap_v3::test::Int;
namespace chain_test = venues::uniswap_v3::test;

namespace {

constexpr std::uint32_t kWeth = 3;
// 现场算出来的，没有对应任何真钱包
std::string wallet_key() {
    return evm::keccak256("quant-trader-test-wallet").hex();
}

struct UniswapWorld : LiveWorld {
    explicit UniswapWorld(const fs::path& where = {}) : LiveWorld(where) {
        instrument_ = kWeth;
        put(root / "refdata.json", json{{"instruments",
                                         {{{"id", kWeth},
                                           {"venue", "uniswap_v3_arb"},
                                           {"kind", "spot"},
                                           {"symbol", "WETHUSDC_500"},
                                           {"price_exp", 4},
                                           {"qty_exp", 4},
                                           {"tick", "0.0001"},
                                           {"lot", "0.0001"},
                                           {"min_notional", "5"},
                                           {"maker_fee", "0"},
                                           {"taker_fee", "0.0005"},
                                           {"slippage", "0"},
                                           {"pool",
                                            {{"base_decimals", 18},
                                             {"quote_decimals", 6},
                                             {"gas_units", 200'000},
                                             {"max_impact", "0.005"}}}}}}}
                                       .dump());
        fs::create_directories(root / "journal");
        config["venues"][0] = {
            {"name", "uniswap_v3_arb"},
            {"gateway", "uniswap_v3"},
            {"instruments", json::array({kWeth})},
            {"options", {{"journal_dir", root / "journal"}, {"calls_per_second", 1'000}}}};
        config["accounts"] = {{{"account_id", 101},
                               {"venue", "uniswap_v3_arb"},
                               {"mode", "live"},
                               {"gateway", {{"credentials_file", root / "uniswap.json"}}}}};
        secret("uniswap.json", {{"private_key", wallet_key()}});
        factory = [this](const VenueSettings& s, venues::MarketConfig m,
                         const std::vector<LiveAccount>& live, const Clock&) {
            auto c = app::uniswap_config(s.options, std::move(m), live);
            c.nodes = {"http://127.0.0.1:" + std::to_string(port)};
            c.poll_ms = 50;
            c.receipt_poll_ms = 20;
            return venues::uniswap_v3::make_gateway(std::move(c));
        };
    }
};

class LiveUniswap : public ::testing::Test {
protected:
    std::optional<UniswapWorld> w;
    std::optional<FakeChain> chain;
    std::optional<FakeNode> node;
    std::optional<net::test::Server> server; // 用着 w 的事件循环，要先拆
    const evm::Address me = evm::PrivateKey::from_hex(wallet_key()).address();

    void SetUp() override { build(); }
    void build(const fs::path& where = {},
               unsigned __int128 liquidity = static_cast<unsigned __int128>(1) << 60) {
        server.reset();
        w.emplace(where);
        chain.emplace();
        node.emplace(*chain);
        const std::int64_t now = core::utc_now_ns() / kSecondNs;
        chain->genesis(now - 2'400, chain_test::kSqrtPrice, liquidity);
        chain->foreign_swap(true, 5); // 历史第一根的开盘价从这里来
        FakeChain::Wallet& mine = chain->wallet(me);
        mine.eth = Int(1) << 57;
        mine.usdc = 5'000'000'000;
        mine.weth = weth(2'000); // 上一次运行留下的 0.2 个
        for (int i = 0; i < 230; ++i)
            chain->mine(10);
        server.emplace(w->io, nullptr, node->script());
        w->port = server->endpoint().port;
        w->feed = [this] { chain->mine(); };
        w->strategy(3, 101, constant_strategy(0.1, kWeth), {kWeth}, true,
                    core::utc_now_ns() + kDay);
    }
    static Int weth(std::int64_t raw) { // 4 位小数
        return Int(raw) * boost::multiprecision::pow(Int(10), 14);
    }
    std::int64_t held() const {
        return static_cast<std::int64_t>(chain->blocks.rbegin()->second.wallets.at(me).weth /
                                         weth(1));
    }
    std::string held_text() const { return format_fixed(held(), 4); }
    std::string position() const { return w->position(101, kWeth); }
    std::uint64_t nonce() const { return chain->blocks.rbegin()->second.wallets.at(me).nonce; }
    void approve_everything() {
        auto& a = chain->wallet(me).allowance;
        a[chain_test::kUsdc] = a[chain_test::kWeth] = Int(1) << 70;
    }
    void start_and_wait_for_a_transaction() {
        w->recovered();
        EXPECT_EQ(position(), "0.2000");
        w->until([&] { return !chain->mempool.empty(); }, "发出一笔交易", std::chrono::seconds(90));
    }
    // 钱包里一共约 5303 美元，目标是十分之一，按 1517 算是 0.3496 个，再扣掉手续费和冲击
    bool there() const { return held() >= 3'460 && held() <= 3'496; }
};

} // namespace

// 交易在途时节点断了，断线期间上了链。恢复以后要认出这笔成交，再平掉。
TEST_F(LiveUniswap, FillsDuringAnOutageAreRecoveredThenFlattened) {
    w->start();
    const Int eth_before = chain->wallet(me).eth;
    start_and_wait_for_a_transaction(); // 第一笔是授权，跟着才是兑换
    // 等到目标说明刚过整分钟，就是第一根实时线的收盘
    const std::int64_t live = core::utc_now_ns() / kMinuteNs * kMinuteNs;
    w->until([&] { return nonce() == 1 && !chain->mempool.empty(); }, "授权上链，兑换发出");
    chain->frozen = me;
    if (chain->mempool.empty()) // 刚好在冻结之前上链了
        GTEST_FAIL() << "没卡住交易";
    node->down = true;
    w->until([&] { return w->account(101)["state"] == "unavailable"; }, "发现断线");
    EXPECT_EQ(held(), 2'000);
    chain->frozen.reset();
    w->until([&] { return held() != 2'000; }, "断线期间上链");
    EXPECT_EQ(position(), "0.2000");
    node->down = false;
    w->until([&] { return w->account(101)["state"] == "active" && position() == held_text(); },
             "恢复以后补上成交");
    w->until([&] { return there(); }, "到位", std::chrono::seconds(90));
    w->reconciled(held_text());

    ASSERT_EQ(w->cmd("flatten", "account:101").status, 200u);
    w->until([&] { return held() == 0 && position() == "0.0000"; }, "平仓",
             std::chrono::seconds(10)); // 不等重试
    w->stop();
    EXPECT_EQ(w->filled(), -2'000); // 一开始就有的 0.2 个也平掉了
    // 手续费减去池子收的 0.05%，剩下的正好是钱包里少掉的 ETH：授权和兑换的 gas 都在里面
    double gas = 0, price = 0;
    for (const auto& f : w->results("fill")) {
        const double side = f["side"], notional = f["price"].get<double>() * f["qty"].get<double>();
        gas += f["fee"].get<double>() - notional * 0.0005 / (side > 0 ? 0.9995 : 1);
        price = f["price"].get<double>() / 1e4;
    }
    const Int spent = eth_before - chain->wallet(me).eth;
    EXPECT_GE(spent, Int(4 * chain->gas_used) * chain->head().base_fee); // 两次授权，两次兑换
    const double expected = static_cast<double>(spent) / 1e18 * price;   // 美元
    EXPECT_NEAR(gas / 1e8, expected, expected * 0.02);
    // 存盘里累计的 gas 也是这么多。每分钟的权益行就是扣掉它再写的
    const auto saved = load_state((w->root / "state/state.json").string());
    EXPECT_NEAR(static_cast<double>(saved.accounts.at(101).gas) / 1e8, expected, expected * 0.02);
    w->warmed_up(live, 1'500, 1'530);
    EXPECT_GT(w->check_replays(), 0u);
}

// 熔断平仓撞上三件麻烦事：开仓单还在途；池子太薄，这一笔的冲击超过平时的上限；链很慢，
// 授权压了二十多秒。哪一件都不该让平仓多等一轮重试（一分钟）。
TEST_F(LiveUniswap, FlattenIsNotHeldUpByAnythingItCanGetPast) {
    // 卖 0.2 个推动价格约 0.6%，上限是 0.5%。加仓的 0.15 个不到 0.5%，发得出去
    build({}, static_cast<unsigned __int128>(2'600'000) * 1'000'000'000);
    chain->frozen = me;
    w->start();
    start_and_wait_for_a_transaction();
    ASSERT_EQ(w->cmd("flatten", "account:101").status, 200u);
    w->until([&] { return w->account(101)["state"] == "flatten"; }, "开始平仓");
    EXPECT_EQ(nonce(), 0u);

    chain->frozen.reset(); // 开仓的授权上链，兑换已经撤了；平仓马上开始，先授权
    w->until([&] { return nonce() == 1 && !chain->mempool.empty(); }, "平仓的授权",
             std::chrono::seconds(10));
    chain->frozen = me;
    w->pump(std::chrono::seconds(21)); // 比挂单的 20 秒期限长：这个期限不管吃单
    EXPECT_EQ(held(), 2'000);
    ASSERT_FALSE(chain->mempool.empty());
    chain->frozen.reset();
    w->until([&] { return held() == 0 && position() == "0.0000"; }, "平仓",
             std::chrono::seconds(10));
    // 一张开仓、一张平仓，没有自己撤掉重来
    EXPECT_EQ(w->metric_of("quant_trader_orders_total{account=\"101\",strategy=\"3\"}"), 2);
    w->stop();
    EXPECT_EQ(w->filled(), -2'000);
    w->check_replays();
}

// 交易发出去、还没上链时被杀，重启时它还没上链。要等它有了结果再接管，不能再买一遍。
TEST_F(LiveUniswap, KilledWithATransactionInFlight) {
    build(child_dir("live_uniswap"));
    w->keep = false;
    approve_everything();
    chain->frozen = me;
    const pid_t child = start_live_child("Uniswap", *w);
    w->until([&] { return node->count["eth_getBalance"] > 0; }, "子进程读了钱包");
    w->until([&] { return !chain->mempool.empty(); }, "发出一笔交易", std::chrono::seconds(90));
    kill_child(child); // 交易一到节点就杀：先记流水再发，它不会忘掉这一笔

    w->start();
    w->pump(std::chrono::seconds(4));
    EXPECT_EQ(w->account(101)["phase"], "reconciling"); // 在途的没有结果，不接管
    chain->frozen.reset();
    w->recovered();
    EXPECT_EQ(position(), held_text());
    EXPECT_TRUE(there()) << held();
    w->until([&] { return w->account(101)["state"] == "active"; }, "开始交易",
             std::chrono::seconds(90));
    w->pump(std::chrono::seconds(1));
    EXPECT_EQ(nonce(), 1u); // 从头到尾只有那一笔
    w->reconciled(held_text());
    w->stop();
    ASSERT_EQ(w->core_logs().size(), 2u);
    w->check_replays();
}

// 链上的交易撤不回来。退出时等它的结果，成交要记进结果文件。
TEST_F(LiveUniswap, StopWaitsForTheTransactionInFlight) {
    approve_everything();
    chain->frozen = me;
    w->start();
    start_and_wait_for_a_transaction();
    const auto thaw = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    w->feed = [this, thaw] {
        if (std::chrono::steady_clock::now() > thaw)
            chain->frozen.reset();
        chain->mine();
    };
    const auto took = w->stop();
    EXPECT_GE(took, std::chrono::milliseconds(900));
    EXPECT_LT(took, std::chrono::seconds(4));
    EXPECT_TRUE(there()) << held();
    EXPECT_EQ(w->filled(), held() - 2'000);
    w->check_replays();
}

TEST(LiveChild, Uniswap) {
    const char* dir = std::getenv("QUANT_TRADER_CHILD_DIR");
    if (!dir)
        GTEST_SKIP() << "只在 KilledWithATransactionInFlight 里用";
    UniswapWorld w(dir);
    run_until_killed(w);
}

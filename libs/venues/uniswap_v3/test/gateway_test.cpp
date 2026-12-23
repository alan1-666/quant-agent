#include "quant/venues/uniswap_v3/gateway.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "fake_chain.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;
using namespace quant::venues::uniswap_v3::test;
using namespace std::chrono_literals;
using core::GatewayCmd;
using core::MdStatus;
using core::OrderKind;
using core::OrderRequest;
using core::OrderStatus;
using core::RejectReason;
using core::Side;
namespace asio = boost::asio;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kMinute = 60'000'000'000;
constexpr std::int64_t kPrice = 15'171'000;
const std::string kKey1 = evm::keccak256("quant-uniswap-test-key").hex(),
                  kKey2 = evm::keccak256("quant-uniswap-test-key-2").hex();

// 网关在自己的线程上回调，这里转回测试的线程，断言都在一个线程上做。
struct Sink final : venues::EventSink {
    asio::io_context& io;
    std::vector<core::Msg> events;
    std::vector<std::pair<std::int64_t, std::string>> raw;
    std::thread::id thread;

    explicit Sink(asio::io_context& context) : io(context) {}
    void on_event(const core::Msg& msg) override {
        asio::post(io, [this, msg, id = std::this_thread::get_id()] {
            events.push_back(msg);
            if (thread == std::thread::id{})
                thread = id;
            EXPECT_EQ(thread, id); // 始终是同一个线程
        });
    }
    void on_raw(std::int64_t ts, std::uint32_t, std::span<const char> frame) override {
        asio::post(io, [this, ts, text = std::string(frame.begin(), frame.end())] {
            raw.emplace_back(ts, text);
        });
    }
};

class GatewayTest : public net::test::NetTest {
protected:
    FakeChain chain;
    FakeNode node{chain}, spare{chain};
    std::unique_ptr<net::test::Server> server, spare_server;
    fs::path dir;
    Config config;
    Sink sink{io};
    std::unique_ptr<venues::Gateway> gw;
    Address one = evm::PrivateKey::from_hex(kKey1).address(),
            two = evm::PrivateKey::from_hex(kKey2).address();
    asio::steady_timer miner{io};
    bool mining = false;
    std::int64_t from_ns = 0;

    void SetUp() override {
        dir = fs::path(testing::TempDir()) /
              ("gateway-" +
               std::string(testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        // 过去十分钟的历史，然后每 5 毫秒一个新块
        const std::int64_t now = core::utc_now_ns() / 1'000'000'000;
        from_ns = (now / 60 - 5) * kMinute;
        chain.genesis(now - 600, kSqrtPrice);
        chain.foreign_swap(true, 5);
        for (const Address& a : {one, two}) {
            FakeChain::Wallet& w = chain.wallet(a);
            w.eth = Int(1) << 57;
            w.usdc = 5'000'000'000;
            w.weth = Int(2) * boost::multiprecision::pow(Int(10), 18);
            w.allowance[kUsdc] = w.allowance[kWeth] = Int(1) << 70;
        }
        for (int i = 0; i < 59; ++i) {
            chain.mine(10);
            if (i % 5 == 0)
                chain.foreign_swap(i % 2 == 0, 10 + i);
        }
        server = std::make_unique<net::test::Server>(io, nullptr, node.script());
        spare_server = std::make_unique<net::test::Server>(io, nullptr, spare.script());
        config.market = {.instruments = {weth_usdc()}, .bars_from_ns = from_ns, .raw = true};
        config.nodes = {url(*server)};
        config.accounts = {{.account_id = 1, .private_key = kKey1},
                           {.account_id = 2, .private_key = kKey2}};
        config.journal_dir = dir.string();
        config.poll_ms = 10;
        config.receipt_poll_ms = 2;
        config.resend_after_ms = 100'000;
        config.request_timeout_ms = 2'000;
        config.calls_per_second = 1'000'000;
        mine_soon();
    }
    void TearDown() override {
        if (gw)
            gw->stop();
        gw.reset();
        fs::remove_all(dir);
    }
    static std::string url(const net::test::Server& s) {
        return "http://127.0.0.1:" + std::to_string(s.endpoint().port);
    }
    void mine_soon() {
        mining = true;
        miner.expires_after(5ms);
        miner.async_wait([this](boost::system::error_code ec) {
            if (ec || !mining) // 到点了、已经在排队的回调，cancel 拦不住
                return;
            chain.mine();
            mine_soon();
        });
    }

    // 让整条链慢 3 分钟：测试里往前跳两分钟，也不会跑到「未来」去。
    void lag_chain() {
        for (auto& [number, block] : chain.blocks)
            block.time_s -= 180;
        chain.behind_s = 180;
        from_ns -= 3 * kMinute;
        config.market.bars_from_ns = from_ns;
        config.max_head_lag_s = 400;
    }
    void start() {
        gw = make_gateway(config);
        gw->start(sink);
    }
    void send(GatewayCmd::Kind kind, std::uint32_t account, OrderRequest o = {}) {
        gw->send({.sent_ns = 0, .kind = kind, .account_id = account, .order = o});
    }
    static OrderRequest order(std::uint64_t cl_id, Side side = Side::Buy,
                              std::int64_t qty = 1'000) {
        const std::int64_t band = kPrice / 100;
        return {.cl_id = cl_id,
                .instrument_id = 3,
                .side = side,
                .kind = OrderKind::Ioc,
                .price = side == Side::Buy ? kPrice + band : kPrice - band,
                .qty = qty,
                .reduce_only = false};
    }
    template <class T> std::vector<T> all() const {
        std::vector<T> out;
        for (const core::Msg& m : sink.events)
            if (const T* x = std::get_if<T>(&m))
                out.push_back(*x);
        return out;
    }
    std::vector<OrderStatus> statuses(std::uint64_t cl_id) const {
        std::vector<OrderStatus> out;
        for (const core::Exec& e : all<core::Exec>())
            if (e.report.cl_id == cl_id)
                out.push_back(e.report.status);
        return out;
    }
    [[nodiscard]] bool reaches(std::uint64_t cl_id, OrderStatus s) {
        return run_until([&] {
            const auto x = statuses(cl_id);
            return std::ranges::find(x, s) != x.end();
        });
    }
    [[nodiscard]] bool venue_is(MdStatus::State s) {
        return run_until([&] {
            const auto x = all<MdStatus>();
            const auto last = std::find_if(x.rbegin(), x.rend(),
                                           [](const MdStatus& m) { return m.instrument_id == 0; });
            return last != x.rend() && last->state == s;
        });
    }
    // 链上已经走完的分钟，K 线都给出来了。
    [[nodiscard]] bool bars_reach_head() {
        return run_until([&] {
            const auto bars = all<core::Kline>();
            return !bars.empty() &&
                   bars.back().open_time_ns / kMinute == chain.head().time_s / 60 - 1;
        });
    }
    // 等一次快照的回答。
    core::AccountState snapshot(std::uint32_t account, std::uint64_t id) {
        send(GatewayCmd::Kind::Snapshot, account, {.cl_id = id});
        core::AccountState found;
        EXPECT_TRUE(run_until([&] {
            for (const auto& a : all<core::AccountState>())
                if (a.snapshot_id == static_cast<std::int64_t>(id)) {
                    found = a;
                    return true;
                }
            return false;
        }));
        return found;
    }
    void expect_contiguous_bars(std::size_t at_least) const {
        const auto bars = all<core::Kline>();
        EXPECT_GE(bars.size(), at_least);
        for (std::size_t i = 0; i < bars.size(); ++i) {
            EXPECT_EQ(bars[i].open_time_ns, from_ns + static_cast<std::int64_t>(i) * kMinute);
            if (i > 0)
                EXPECT_EQ(bars[i].open, bars[i - 1].close);
        }
    }
};

} // namespace

// 补历史、接实时、断线、恢复：K 线不漏不重。录下来的原始帧重放一遍，结果一样。
TEST_F(GatewayTest, MarketDataSurvivesOutage) {
    config.accounts.clear();
    config.journal_dir.clear();
    lag_chain();
    start();
    EXPECT_EQ(gw->venue(), core::Venue::UniswapV3Arb);
    ASSERT_TRUE(bars_reach_head());
    const auto first = all<MdStatus>();
    ASSERT_GE(first.size(), 2U);
    EXPECT_EQ(first[0].instrument_id, 0U); // 还没连上，先报不可用
    EXPECT_EQ(first[0].state, MdStatus::State::Unavailable);
    ASSERT_TRUE(venue_is(MdStatus::State::Ok));
    EXPECT_EQ(all<core::Kline>()[0].backfill, 1U);

    node.down = true;
    ASSERT_TRUE(venue_is(MdStatus::State::Unavailable));
    chain.foreign_swap(false, 30); // 断线期间照样有成交、有新的一分钟
    chain.mine(60);
    chain.foreign_swap(true, 20);
    chain.mine(60);
    node.down = false;
    ASSERT_TRUE(venue_is(MdStatus::State::Ok));
    ASSERT_TRUE(bars_reach_head());

    for (auto& [number, block] : chain.blocks) // 处理过的块换了内容：自己从头对
        block.fork = 1;
    chain.foreign_swap(true, 15);
    chain.mine(60);
    ASSERT_TRUE(bars_reach_head());
    ASSERT_TRUE(venue_is(MdStatus::State::Ok));
    std::string metrics;
    gw->write_metrics(metrics);
    EXPECT_NE(metrics.find("quant_gateway_feed_resets_total{venue=\"uniswap_v3_arb\"} 1\n"),
              std::string::npos);
    expect_contiguous_bars(7);
    const auto bbos = all<core::Bbo>();
    EXPECT_TRUE(std::ranges::all_of(
        bbos, [](const core::Bbo& b) { return b.bid > 0 && b.bid == b.ask && b.bid_qty == 0; }));
    EXPECT_GT(gw->heartbeat_ns(), 0);

    gw->stop();
    io.restart();
    io.poll(); // 停之前投递过来的
    Feed replay({.instrument = weth_usdc(),
                 .pool = config.pool,
                 .bars_from_ns = from_ns,
                 .confirmations = config.confirmations,
                 .log_chunk = config.log_chunk});
    std::vector<core::Msg> again;
    int refused = 0;
    for (const auto& [ts, frame] : sink.raw) {
        try {
            replay.on_frame(ts, frame, again);
        } catch (const NodeError&) { // 当时也报过错的那些
            ++refused;
        }
    }
    EXPECT_GE(refused, 3);
    EXPECT_EQ(replay.resets(), 1U);
    const auto numbers = [](const core::Kline& k) {
        return std::vector{k.recv_ts, k.open_time_ns, k.open,   k.high,
                           k.low,     k.close,        k.volume, std::int64_t{k.backfill}};
    };
    std::vector<std::vector<std::int64_t>> bars, want;
    for (const core::Msg& m : again)
        if (const auto* k = std::get_if<core::Kline>(&m))
            bars.push_back(numbers(*k));
    for (const core::Kline& k : all<core::Kline>())
        want.push_back(numbers(k));
    EXPECT_EQ(bars, want);
}

// 主节点漏事件，换到备用节点接着走，不报错的 K 线，也不断。
TEST_F(GatewayTest, FallsBackWhenANodeGivesInconsistentData) {
    config.accounts.clear();
    config.nodes.push_back(url(*spare_server));
    lag_chain();
    start();
    ASSERT_TRUE(run_until([&] { return all<core::Kline>().size() >= 4; }));
    node.lag = 5'000; // 主节点忽然退回去很多
    const int asked = spare.requests;
    ASSERT_TRUE(run_until([&] { return spare.requests > asked + 5; }));
    chain.mine(60);
    const std::size_t before = all<core::Kline>().size();
    ASSERT_TRUE(run_until([&] { return all<core::Kline>().size() > before; }));
    expect_contiguous_bars(5);
}

TEST_F(GatewayTest, OrderFillAndSnapshot) {
    start();
    const core::AccountState before = snapshot(1, 1001);
    EXPECT_EQ(before.account_id, 1U);
    EXPECT_EQ(before.n_positions, 1U);
    EXPECT_EQ(before.wallet, before.equity);
    EXPECT_EQ(before.maint_margin, 0);

    chain.min_tip = 1'000; // 先卡住，这时要快照，要等成交之后才答
    send(GatewayCmd::Kind::New, 1, order(11));
    ASSERT_TRUE(reaches(11, OrderStatus::New));
    send(GatewayCmd::Kind::Snapshot, 1, {.cl_id = 1002});
    send(GatewayCmd::Kind::Snapshot, 1, {.cl_id = 1003}); // 只答最新的
    send(GatewayCmd::Kind::Query, 1, order(11));
    ASSERT_TRUE(run_until([&] { return statuses(11).size() == 2; })); // 查单：还是 New
    EXPECT_EQ(all<core::AccountState>().size(), 1U);
    chain.min_tip = 0;
    ASSERT_TRUE(run_until([&] { return all<core::PositionState>().size() == 2; }));
    const core::AccountState after = all<core::AccountState>()[1];
    EXPECT_EQ(after.snapshot_id, 1003);
    EXPECT_EQ(statuses(11), (std::vector{OrderStatus::New, OrderStatus::New, OrderStatus::Filled}));

    // PositionState 紧跟着 AccountState，编号一样
    for (std::size_t i = 0; i < sink.events.size(); ++i)
        if (const auto* a = std::get_if<core::AccountState>(&sink.events[i])) {
            ASSERT_LT(i + 1, sink.events.size());
            const auto* p = std::get_if<core::PositionState>(&sink.events[i + 1]);
            ASSERT_TRUE(p);
            EXPECT_EQ(p->snapshot_id, a->snapshot_id);
            EXPECT_EQ(p->account_id, 1U);
            EXPECT_EQ(p->instrument_id, 3U);
            EXPECT_EQ(p->position, a->snapshot_id == 1001 ? 20'000 : 21'000);
        }

    // 清空持仓之后，快照里没有这个品种
    send(GatewayCmd::Kind::New, 1, order(12, Side::Sell, 21'000));
    ASSERT_TRUE(reaches(12, OrderStatus::Filled));
    EXPECT_EQ(snapshot(1, 1004).n_positions, 0U);
    // 快照的编号始终是要的那几个，没有主动推的
    for (const auto& a : all<core::AccountState>())
        EXPECT_GE(a.snapshot_id, 1001);
}

// 撤单：还在排队的能撤，已经发出去的撤不回来，成交照常会到。
TEST_F(GatewayTest, CancelAndCancelAll) {
    start();
    snapshot(1, 1);
    chain.min_tip = 1'000;
    send(GatewayCmd::Kind::New, 1, order(21));
    send(GatewayCmd::Kind::New, 1, order(22));
    send(GatewayCmd::Kind::New, 1, order(23));
    send(GatewayCmd::Kind::New, 1, order(24));
    ASSERT_TRUE(reaches(21, OrderStatus::New));
    send(GatewayCmd::Kind::Query, 1, order(22)); // 还在排队：不出声
    send(GatewayCmd::Kind::Cancel, 1, order(22));
    ASSERT_TRUE(reaches(22, OrderStatus::Canceled));
    EXPECT_EQ(statuses(22).size(), 1U);
    send(GatewayCmd::Kind::Cancel, 1, order(21));
    ASSERT_TRUE(reaches(21, OrderStatus::Rejected));
    EXPECT_EQ(all<core::Exec>().back().report.reason, RejectReason::UnknownOrder);

    send(GatewayCmd::Kind::CancelAll, 1);
    ASSERT_TRUE(reaches(24, OrderStatus::Canceled));
    EXPECT_EQ(statuses(23), std::vector{OrderStatus::Canceled});
    send(GatewayCmd::Kind::Query, 1, order(99));
    ASSERT_TRUE(run_until([&] { return all<core::NotFound>().size() == 1; }));
    EXPECT_EQ(all<core::NotFound>()[0].cl_id, 99U);
    chain.min_tip = 0;
    ASSERT_TRUE(reaches(21, OrderStatus::Filled));
    EXPECT_EQ(chain.wallet(one).nonce, 1U); // 链上只有一笔
}

// CancelAll 来的时候单子正在准备、还没签名：撤掉，什么都不发。
TEST_F(GatewayTest, CancelAllStopsTheOrderBeingPrepared) {
    start();
    snapshot(1, 1);
    node.before = [&](const std::string& method) {
        if (method == "eth_estimateGas")
            send(GatewayCmd::Kind::CancelAll, 1);
    };
    send(GatewayCmd::Kind::New, 1, order(25));
    ASSERT_TRUE(reaches(25, OrderStatus::Canceled));
    EXPECT_EQ(statuses(25).size(), 1U);
    EXPECT_EQ(node.count["eth_sendRawTransaction"], 0);
}

// 排队排过了截止时间的单不再做：行情早就变了。
TEST_F(GatewayTest, OrdersQueuedTooLongAreRejected) {
    config.deadline_s = 2;
    chain.mine(); // 开头的历史停在十秒前，截止时间会跟着算早
    start();
    snapshot(1, 1);
    chain.min_tip = 1'000;
    send(GatewayCmd::Kind::New, 1, order(26));
    ASSERT_TRUE(reaches(26, OrderStatus::New));
    node.down = true; // 前一张查不到结果，后一张只能排着
    send(GatewayCmd::Kind::New, 1, order(27));
    const auto queued = std::chrono::steady_clock::now();
    ASSERT_TRUE(run_until([&] { return std::chrono::steady_clock::now() - queued > 2'100ms; }));
    EXPECT_TRUE(statuses(27).empty());
    chain.min_tip = 0;
    node.down = false;
    ASSERT_TRUE(run_until([&] { return !statuses(27).empty(); }));
    EXPECT_EQ(statuses(27), std::vector{OrderStatus::Rejected});
    EXPECT_LE(node.count["eth_sendRawTransaction"], 1);
}

// 链停了：行情报不可用，新单拒掉。链接着走，自己恢复。
TEST_F(GatewayTest, HaltedChainIsUnavailable) {
    config.max_head_lag_s = 2;
    start();
    ASSERT_TRUE(venue_is(MdStatus::State::Ok));
    mining = false;
    miner.cancel();
    ASSERT_TRUE(venue_is(MdStatus::State::Unavailable));
    send(GatewayCmd::Kind::New, 1, order(28));
    ASSERT_TRUE(reaches(28, OrderStatus::Rejected));
    EXPECT_EQ(node.count["eth_sendRawTransaction"], 0);
    mine_soon();
    ASSERT_TRUE(venue_is(MdStatus::State::Ok));
}

// 行情再忙，也不动用留给下单的 40 个名额：桶里 100 个、每秒补 100 个，
// 它发出 n 个调用至少要过 (n − 60) ÷ 100 秒。
TEST_F(GatewayTest, MarketDataLeavesQuotaForOrders) {
    config.calls_per_second = 100;
    config.log_chunk = 1; // 一次一个块，一直有得忙
    const auto begin = std::chrono::steady_clock::now();
    start();
    const auto calls = [&] {
        int n = 0;
        for (const auto& [method, count] : node.count)
            n += count;
        return n;
    };
    for (int n = 80; n <= 160; n += 40) {
        ASSERT_TRUE(run_until([&] { return calls() >= n; }));
        const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - begin;
        EXPECT_GE(spent.count() * 100 + 60 + 1, calls());
    }
}

// 一个账户卡住，不影响另一个。
TEST_F(GatewayTest, AccountsAreIsolated) {
    start();
    snapshot(1, 1);
    snapshot(2, 2);
    chain.frozen = one;
    send(GatewayCmd::Kind::New, 1, order(31));
    ASSERT_TRUE(reaches(31, OrderStatus::New));
    send(GatewayCmd::Kind::New, 2, order(32));
    ASSERT_TRUE(reaches(32, OrderStatus::Filled));
    EXPECT_EQ(statuses(31), std::vector{OrderStatus::New});
    for (const auto& e : all<core::Exec>())
        EXPECT_EQ(e.account_id, e.report.cl_id == 31 ? 1U : 2U);
    send(GatewayCmd::Kind::CancelAll, 2);
    EXPECT_THROW(send(GatewayCmd::Kind::New, 3, order(33)), std::invalid_argument);
}

// 演练：在途的时候停机，重启之后先把结果查出来，再回答快照。
TEST_F(GatewayTest, RestartWithOrderInFlight) {
    start();
    snapshot(1, 1);
    chain.min_tip = 1'000;
    send(GatewayCmd::Kind::New, 1, order(41));
    ASSERT_TRUE(reaches(41, OrderStatus::New));
    gw->stop();
    gw->stop(); // 可以重复调
    bool ran = false;
    gw->post([&] { ran = true; });
    gw.reset();
    EXPECT_FALSE(ran);
    ASSERT_TRUE(run_until([&] { return true; }));
    io.poll();
    sink.events.clear();
    sink.thread = {};

    start();
    send(GatewayCmd::Kind::CancelAll, 1);
    send(GatewayCmd::Kind::Snapshot, 1, {.cl_id = 5});
    const int asked = node.count["eth_getTransactionReceipt"];
    ASSERT_TRUE(run_until([&] { return node.count["eth_getTransactionReceipt"] > asked + 5; }));
    EXPECT_TRUE(all<core::AccountState>().empty());
    chain.min_tip = 0;
    ASSERT_TRUE(run_until([&] { return !all<core::PositionState>().empty(); }));
    EXPECT_EQ(statuses(41), std::vector{OrderStatus::Filled});
    EXPECT_EQ(all<core::PositionState>()[0].position, 21'000);
}

// 节点连上了不说话，停机也要马上能停。
TEST_F(GatewayTest, StopsWhileRequestsAreHanging) {
    net::test::Server mute(io, nullptr, [](net::Stream& s, int) -> asio::awaitable<void> {
        std::array<char, 256> trash;
        for (;;)
            co_await s.async_read_some(asio::buffer(trash), asio::use_awaitable);
    });
    config.nodes = {url(mute)};
    config.request_timeout_ms = 60'000;
    start();
    ASSERT_TRUE(run_until([&] { return mute.accepted() > 0; }));
    auto stopped = std::async(std::launch::async, [&] { gw->stop(); });
    EXPECT_EQ(stopped.wait_for(5s), std::future_status::ready);
}

// 配置和链对不上：一直不可用，不答快照，更不下单。
TEST_F(GatewayTest, StaysUnavailableWhenSetupIsWrong) {
    config.chain_id = 1;
    start();
    send(GatewayCmd::Kind::Snapshot, 1, {.cl_id = 5});
    send(GatewayCmd::Kind::New, 1, order(51));
    ASSERT_TRUE(run_until([&] { return node.requests >= 1 && !all<MdStatus>().empty(); }));
    io.run_for(100ms); // 证明「没有发生」，只能给一小段时间
    EXPECT_TRUE(all<core::AccountState>().empty());
    EXPECT_TRUE(all<core::Bbo>().empty());
    EXPECT_TRUE(venue_is(MdStatus::State::Unavailable));
    EXPECT_EQ(node.count["eth_sendRawTransaction"], 0);
}

TEST_F(GatewayTest, Metrics) {
    start();
    snapshot(1, 1);
    send(GatewayCmd::Kind::New, 1, order(61));
    ASSERT_TRUE(reaches(61, OrderStatus::Filled));
    std::string out;
    gw->write_metrics(out);
    for (const char* line :
         {"quant_gateway_reconnects_total{venue=\"uniswap_v3_arb\"} 0\n",
          "quant_gateway_sign_seconds_count{venue=\"uniswap_v3_arb\"} 1\n",
          "quant_gateway_order_round_trip_seconds_count{venue=\"uniswap_v3_arb\"} 1\n",
          "# TYPE quant_gateway_parse_seconds histogram\n"})
        EXPECT_NE(out.find(line), std::string::npos) << line << out;
    const auto types = [&] {
        std::size_t n = 0;
        for (std::size_t at = 0; (at = out.find("# TYPE", at)) != std::string::npos; ++at)
            ++n;
        return n;
    };
    const std::size_t n = types();
    gw->write_metrics(out); // 别的网关写过的 TYPE 行不重复
    EXPECT_EQ(types(), n);
}

TEST_F(GatewayTest, BadConfigThrows) {
    const Config good = config;
    const auto bad = [&](auto change) {
        config = good;
        change(config);
        EXPECT_THROW((void)make_gateway(config), std::exception);
    };
    bad([](Config& c) { c.market.instruments.clear(); });
    bad([](Config& c) { c.market.instruments[0].venue = "binance_um"; });
    bad([](Config& c) { c.market.bars_from_ns += 1; });
    bad([](Config& c) { c.market.bars_from_ns = 0; });
    bad([](Config& c) { c.nodes.clear(); });
    bad([](Config& c) { c.nodes = {"http://example.com/key"}; }); // 密钥不能明文走外网
    for (const char* node : {"https://example.com/rpc\n", "https://example.com/rpc ",
                             "https://exa mple.com/x", "https://example.com?apikey=SECRETSECRET",
                             "https://user@example.com/x", "ftp://example.com/", "https://", ""}) {
        config = good;
        config.nodes = {node};
        try {
            (void)make_gateway(config);
            ADD_FAILURE() << "应当报错：" << node;
        } catch (const std::invalid_argument& e) {
            EXPECT_EQ(std::string(e.what()).find("SECRET"), std::string::npos) << e.what();
        }
    }
    bad([](Config& c) { c.confirmations = 51; });
    bad([](Config& c) { c.confirmations = -1; });
    bad([](Config& c) { c.pool = "0x12"; });
    bad([](Config& c) { c.accounts[1].account_id = 1; });
    bad([](Config& c) { c.accounts[1].private_key = c.accounts[0].private_key; });
    bad([](Config& c) { c.journal_dir.clear(); });
    bad([](Config& c) { c.max_gas_fee_wei = 0; });
    bad([](Config& c) { c.deadline_s = 0; });
    bad([](Config& c) { c.max_bumps = 100; });
    config = good;
    EXPECT_NO_THROW((void)make_gateway(config));
    try {
        config.accounts[0].private_key = "0x1234secret";
        (void)make_gateway(config);
        ADD_FAILURE() << "应当报错";
    } catch (const std::exception& e) {
        EXPECT_EQ(std::string(e.what()).find("1234"), std::string::npos) << e.what();
    }
}

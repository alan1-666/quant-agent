// 核心线程的热路径不许向系统要内存（路线图 X5，docs/perf/x5-zero-alloc.md）。
//
// 换掉全局 operator new（和 asio 用的
// aligned_alloc），只数核心线程的。整个交易进程照常跑：假行情、真的 .wasm、模拟账户，
// 每分钟换一次仓。先热身，让各个容器长到够用；之后「行情 → 决定 → 出命令 → 回报」一次都不许分配。

#include "world.hpp"

#include "quant/evm/keccak.hpp"
#include "quant/venues/binance/gateway.hpp"
#include "quant/venues/hyperliquid/gateway.hpp"
#include "quant/venues/uniswap_v3/gateway.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <execinfo.h>

using namespace quant;
using namespace quant::trader;
using namespace quant::trader::test;

namespace {

thread_local bool t_core = false; // 这个线程是核心线程
std::atomic<bool> g_armed{false};
std::atomic<std::uint64_t> g_count{0};

// 每个分配点记一份调用栈，出问题时能直接看到是哪里
struct Site {
    void* frames[24];
    int n = 0;
    std::uint64_t count = 0;
};
Site g_sites[64];
int g_n_sites = 0; // 只有核心线程写

void note() {
    if (!t_core || !g_armed.load(std::memory_order_relaxed))
        return;
    g_count.fetch_add(1, std::memory_order_relaxed);
    Site s;
    s.n = ::backtrace(s.frames, 24);
    for (int i = 0; i < g_n_sites; ++i)
        if (g_sites[i].n == s.n && std::memcmp(g_sites[i].frames, s.frames,
                                               sizeof(void*) * static_cast<unsigned>(s.n)) == 0) {
            ++g_sites[i].count;
            return;
        }
    if (g_n_sites < 64) {
        s.count = 1;
        g_sites[g_n_sites++] = s;
    }
}

void* take(std::size_t n) {
    note();
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void* take(std::size_t n, std::align_val_t align) {
    note();
    void* p = nullptr;
    if (::posix_memalign(&p, std::max(sizeof(void*), static_cast<std::size_t>(align)), n) != 0)
        throw std::bad_alloc();
    return p;
}

} // namespace

// 不带异常的、数组的，标准库默认都转到这两个
void* operator new(std::size_t n) {
    return take(n);
}
void* operator new(std::size_t n, std::align_val_t align) {
    return take(n, align);
}
// asio 的 post 绕过 operator new，直接调这个
extern "C" void* aligned_alloc(std::size_t align, std::size_t n) {
    return take(n, std::align_val_t{align});
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}
void operator delete(void* p, std::align_val_t) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    std::free(p);
}

namespace {

// 命令是核心线程发出来的，所以谁调 post 谁就是核心线程（启动时绑核那次除外，测试里不绑）。
class MarkCore final : public venues::Gateway {
public:
    explicit MarkCore(std::unique_ptr<venues::Gateway> inner) : inner_(std::move(inner)) {}
    Venue venue() const override { return inner_->venue(); }
    void start(venues::EventSink& sink) override { inner_->start(sink); }
    void stop() override { inner_->stop(); }
    void send(const GatewayCmd& cmd) override {
        t_core = true;
        inner_->send(cmd);
    }
    void post(std::function<void()> fn) override {
        t_core = true;
        inner_->post(std::move(fn));
    }
    std::int64_t heartbeat_ns() const override { return inner_->heartbeat_ns(); }
    void write_metrics(std::string& out) const override { inner_->write_metrics(out); }

private:
    std::unique_ptr<venues::Gateway> inner_;
};

} // namespace

TEST(HotPath, CoreThreadDoesNotAllocateAfterWarmUp) {
    World w;
    w.wrap = [](std::unique_ptr<FakeGateway> g) {
        return std::make_unique<MarkCore>(std::move(g));
    };
    // 仓位小一点：来回换手亏掉的手续费不能碰到当日亏损的熔断
    // 101 马上吃单，每分钟都成交；102 先挂单，隔一会儿撤掉重挂
    w.config["accounts"][0]["algo"] = "immediate";
    w.strategy(3, 101, flip_strategy(0.05));
    w.strategy(4, 102, flip_strategy(0.05));
    w.start();
    w.advance(10 * kMinuteNs); // 热身
    auto orders = [&] {
        const std::string m = "\n" + w.http("GET", "/metrics").body;
        return metric(m, "quant_trader_orders_total{account=\"101\",strategy=\"3\"}") +
               metric(m, "quant_trader_orders_total{account=\"102\",strategy=\"4\"}");
    };
    const double before = orders();
    const std::int64_t from = *w.now;

    g_count = 0; // --gtest_repeat 时上一遍的不能算进来
    g_n_sites = 0;
    g_armed = true;
    w.advance(60 * kMinuteNs);
    g_armed = false;

    if (const char* to = std::getenv("QUANT_ALLOC_METRICS")) // 量延迟时用，见文档
        put(to, w.http("GET", "/metrics").body);
    const double sent = orders() - before;
    w.stop();
    const auto fills = w.results("fill");
    const auto filled = std::ranges::count_if(
        fills, [&](const json& f) { return f["ts_ns"].get<std::int64_t>() > from; });
    EXPECT_GE(sent, 120);  // 两个账户每分钟都真的下了单
    EXPECT_GE(filled, 50); // 也真的成交了
    EXPECT_EQ(g_count.load(), 0u);
    std::printf("60 分钟：下单 %.0f 张，成交 %td 笔，核心线程分配 %llu 次\n", sent, filled,
                static_cast<unsigned long long>(g_count.load()));
    for (int i = 0; i < g_n_sites; ++i) {
        std::printf("---- 分配点 %d，%llu 次\n", i + 1,
                    static_cast<unsigned long long>(g_sites[i].count));
        std::fflush(stdout);
        ::backtrace_symbols_fd(g_sites[i].frames + 1, g_sites[i].n - 1, 1);
    }
}

// 上面那条接的是假网关。三家真网关「收下命令、转给 io 线程」也是核心线程做的，单独量。
// 地址指向本机一个关着的端口：连不上，但命令照样要送到 io 线程。
TEST(HotPath, HandingACommandToARealGatewayDoesNotAllocate) {
    struct Quiet final : venues::EventSink {
        void on_event(const core::Msg&) override {}
    } sink;
    World w;
    const net::Endpoint nowhere{.host = "127.0.0.1", .port = 1, .tls = false};
    const auto key = evm::keccak256("quant-trader-alloc-test"); // 没有对应任何真钱包
    const auto market = [&](core::Venue venue) {
        core::Instrument i{.id = 1, .symbol = "XUSDT", .price_exp = 2, .qty_exp = 4};
        i.venue = core::to_string(venue);
        i.tick = i.lot = 1;
        if (venue == core::Venue::UniswapV3Arb) {
            i.kind = core::Kind::Spot;
            i.taker_fee = 50'000;
            i.pool = {.base_decimals = 18,
                      .quote_decimals = 6,
                      .gas_units = 200'000,
                      .max_impact = 500'000};
        }
        return venues::MarketConfig{
            .instruments = {i}, .bars_from_ns = (core::utc_now_ns() / kMinuteNs - 10) * kMinuteNs};
    };
    std::vector<std::unique_ptr<venues::Gateway>> gateways;
    gateways.push_back(venues::binance::make_gateway(
        {.market = market(core::Venue::BinanceUm),
         .rest = nowhere,
         .stream = nowhere,
         .ws_api = nowhere,
         .accounts = {{.account_id = 1, .credentials = {"k", "s"}, .leverage = 1}}}));
    std::vector<venues::hyperliquid::Account> wallet; // 只能移动，不能写在花括号里
    wallet.push_back({.account_id = 1,
                      .api_key = evm::PrivateKey(key.be),
                      .master = evm::Address::parse("0x" + std::string(40, '1')),
                      .leverage = 1});
    gateways.push_back(
        venues::hyperliquid::make_gateway({.market = market(core::Venue::Hyperliquid),
                                           .client = {.api = nowhere, .mainnet = false},
                                           .accounts = std::move(wallet),
                                           .log = [](std::string_view) {}}));
    gateways.push_back(
        venues::uniswap_v3::make_gateway({.market = market(core::Venue::UniswapV3Arb),
                                          .nodes = {"http://127.0.0.1:1"},
                                          .accounts = {{.account_id = 1, .private_key = key.hex()}},
                                          .journal_dir = w.root.string()}));

    t_core = true;
    for (auto& g : gateways) {
        g->start(sink);
        std::atomic<std::uint64_t> done{0};
        const std::uint64_t before = g_count.load();
        for (std::uint64_t i = 1; i <= 1'000; ++i) {
            g_armed = i > 100; // 前 100 条热身
            // 撤一张不存在的单，紧跟一个函数，等它跑到再发下一条
            g->send({.sent_ns = 0,
                     .kind = core::GatewayCmd::Kind::Cancel,
                     .account_id = 1,
                     .order = {.cl_id = i, .instrument_id = 1}});
            g->post([&done] { ++done; });
            g_armed = false;
            while (done.load() < i)
                std::this_thread::yield();
        }
        EXPECT_EQ(g_count.load() - before, 0u) << core::to_string(g->venue());
        g->stop();
    }
    t_core = false;
}

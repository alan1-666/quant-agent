#pragma once

// 网关内部各部分共用的东西。除了 Metrics，都只在 io 线程上用。

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "quant/core/histogram.hpp"
#include "quant/venues/hyperliquid/gateway.hpp"

namespace quant::venues::hyperliquid {

// io 线程写，别的线程随时可以读。
struct Metrics {
    std::atomic<std::uint64_t> market_reconnects{0}, private_reconnects{0};
    std::atomic<std::uint64_t> parse_errors{0}, bar_conflicts{0};
    std::atomic<std::int64_t> accounts_refused{0}, without_dead_man{0};
    core::Histogram throttle_wait, parse;
    ClientMetrics client;
};

struct Context {
    boost::asio::io_context& io;
    boost::asio::ssl::context& tls;
    const Config& config;
    Metrics& metrics;
    Throttle throttle;
    EventSink* sink = nullptr;
    // 见过的最新的出块时间（毫秒），来自 bbo。判断「这一分钟过完了」「这张单已经过期」都用它，
    // 不用本机的钟：本机的钟可能不准，出块时间就是交易所自己判断时用的。
    std::int64_t chain_ms = 0;
    std::function<void()> changed{}; // 某个账户的可用状态变了
    // 死人开关每次往后推这么久：剩三分之二时续，剩四分之一还没续上就不再放新的挂单。
    // 只有测试会改它，免得测试等一分钟。
    std::int64_t dead_man_ms = 60'000;

    void log(const std::string& text) const { config.log(text); }
    void emit(const core::Msg& msg) const { sink->on_event(msg); }
    const core::Instrument* by_id(std::uint32_t id) const {
        for (const auto& i : config.market.instruments)
            if (i.id == id)
                return &i;
        return nullptr;
    }
    const core::Instrument* by_coin(std::string_view coin) const {
        for (const auto& i : config.market.instruments)
            if (i.symbol == coin)
                return &i;
        return nullptr;
    }
};

// 应用层心跳。官方规定 60 秒没有消息就断开，而 WebSocket 自带的 ping 不算消息。
inline constexpr std::int64_t kPingNs = 30'000'000'000;
inline constexpr const char* kPing = R"({"method":"ping"})";
// 订阅这么久没确认就再发一次。被拒绝时连接不会断（12-24 实测），所以只补发没确认的：
// 例如官方每个 IP 最多订阅 10 个用户，名额空出来就好了。
inline constexpr std::int64_t kResubscribeNs = 3'000'000'000;
std::string subscribe(const char* type, const char* key, std::string_view value,
                      const char* interval = nullptr);

} // namespace quant::venues::hyperliquid

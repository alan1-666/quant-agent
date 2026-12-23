#pragma once

// 内部头：对着一主几备的节点发 JSON-RPC。协程写法，全部在 io 线程上。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "quant/core/histogram.hpp"
#include "quant/net/http_client.hpp"
#include "quant/net/rate_limiter.hpp"

namespace quant::venues::uniswap_v3 {

namespace asio = boost::asio;

// 一个网关一份，写的只有 io 线程。
struct Stats {
    std::atomic<std::uint64_t> node_switches{0}, rate_limited{0}, resets{0}, conflicts{0};
    core::Histogram parse, sign, round_trip, rate_wait;
};

struct Node {
    net::Endpoint endpoint;
    std::string target; // 路径里可能有密钥，不能进日志
    net::RateLimiter limiter;
};
// 几个 Rpc 对象各有自己的连接（查行情慢了不挡下单），限频和统计是共用的。
struct Shared {
    std::vector<Node> nodes;
    Stats stats;
    // 地址不对抛 std::invalid_argument，信息里不带地址。
    Shared(const std::vector<std::string>& urls, std::int64_t calls_per_second);
};

asio::awaitable<void> sleep_for(std::int64_t ms);

class Rpc {
public:
    // reserve：给别人留多少名额。行情用的那个留一些，补历史时才不会把下单和查单挡在后面。
    Rpc(asio::io_context& io, asio::ssl::context& tls, std::shared_ptr<Shared> shared,
        std::int64_t timeout_ms, int reserve = 0);

    // 响应里的密钥一进来就抹掉（节点的报错可能引用请求的地址），所以后面的日志、异常、
    // 录下来的原始帧里都不会有。
    // 从当前节点开始挨个试，都不行抛 NodeError。只能用来读，或者发重复了也没关系的东西。
    asio::awaitable<std::string> post(std::string body, int calls);
    // 只问当前节点一次，结果原样返回，由调用方分辨有没有发出去。
    asio::awaitable<net::HttpResponse> post_once(std::string body, int calls);

    void next_node();
    std::size_t node() const { return current_; }
    std::size_t size() const { return clients_.size(); }
    Stats& stats() { return shared_->stats; }
    void log(std::string text); // 写到标准错误。连着几条一样的只写一次
    void stop();                // 没完成的请求都以 operation_aborted 结束

private:
    std::string redact(std::string text) const;

    std::shared_ptr<Shared> shared_;
    std::vector<std::unique_ptr<net::HttpClient>> clients_;
    std::chrono::milliseconds timeout_;
    int reserve_;
    std::size_t current_ = 0;
    std::string last_log_;
};

struct Config;
void wipe(Config& config); // 把私钥的文本清零
// 配置和链上的对不上：链号、池子的两个代币和费率、小数位、路由合约。重试没有用。
struct SetupError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// 每个节点都核对一遍，连不上的跳过；一个都连不上抛 NodeError。
asio::awaitable<void> check_setup(Rpc& rpc, const Config& config);

} // namespace quant::venues::uniswap_v3

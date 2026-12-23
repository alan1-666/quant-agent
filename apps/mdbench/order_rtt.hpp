#pragma once

// 练习项 X6：同一张单，走 REST 和走 WebSocket API，从发出到收到应答各要多久。
//
// 只连币安测试网，地址写死：除了测试网的两个域名，只认本机（测试用的假交易所），别的一律拒绝。
// 每一对里两条通道各挂一张离盘口很远的只挂单、再撤掉，先后随机。交替着来，网络忽快忽慢
// 对两边的影响一样；分两段各跑几分钟的话，差别可能只是时段不同。

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "quant/net/endpoint.hpp"
#include "quant/venues/binance/client.hpp"

namespace quant::mdbench {

struct OrderRttConfig {
    // 2026-12-24 对着官方文档核实。
    net::Endpoint rest{.host = "demo-fapi.binance.com"};
    net::Endpoint ws_api{.host = "testnet.binancefuture.com"};
    venues::binance::Credentials credentials{};
    std::string symbol = "BTCUSDT";
    int rounds = 200; // 多少对
    int warmup = 10;  // 开头这么多对不算：连接刚建好，拥塞窗口、对方的缓存都是冷的
    std::chrono::milliseconds gap{300}; // 每个请求之间歇这么久，免得碰到下单频率的上限
    // 有过结果不明的请求时，收尾前等这么久：超过 recvWindow，对方就不会再执行它了。
    std::chrono::milliseconds settle{6'000};
    const bool* stop = nullptr; // 变成 true 就提前收尾
};

struct OrderRttReport {
    struct Channel {
        std::vector<std::int64_t> place, cancel; // 纳秒，按发生的先后
        int failed = 0;                          // 没拿到明确成功的次数，不进分布
    };
    Channel rest, ws_api;
    std::string last_error;
};

// 第 q 分位，精确值。样本是空的返回 0。
std::int64_t quantile(std::vector<std::int64_t> samples, double q);

// 地址不对抛 std::invalid_argument；开始前这个品种已经有挂单、失败太多次、最后没撤干净，
// 抛 std::runtime_error。不管怎么结束，都先撤掉这个品种的全部挂单，再核对一遍确实没有了。
boost::asio::awaitable<OrderRttReport>
run_order_rtt(boost::asio::io_context& io, boost::asio::ssl::context& tls, OrderRttConfig config);

} // namespace quant::mdbench

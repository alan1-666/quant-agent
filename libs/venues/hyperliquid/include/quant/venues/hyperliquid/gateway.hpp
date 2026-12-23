#pragma once

// Hyperliquid 永续的网关。行为约定见 quant/venues/gateway.hpp，讲解见
// docs/notes/hyperliquid-gateway.md。

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "quant/venues/gateway.hpp"
#include "quant/venues/hyperliquid/client.hpp"

namespace quant::venues::hyperliquid {

struct Config {
    // bars_from_ns 最早只能到 4999 分钟之前（交易所只留最近 5000 根，含还没收盘的那根），
    // 更早就抛异常，不会悄悄少给。
    MarketConfig market;
    // REST 和 WebSocket 是同一个地址。换测试网时 mainnet 也要改成 false。
    ClientConfig client{};
    std::vector<Account> accounts{}; // 可以为空：只要行情
    // 给这个网关用的限频权重。官方每个 IP 每分钟 1200，要给独立守护进程留一份。
    int weight_per_minute = 800;
    // 交易所不让设定时全撤（官方可能要求先有一定的成交量）时，要不要照样挂单。
    // 不允许的话，只挂单的单一律在本地拒绝，IOC 不受影响。
    bool allow_without_dead_man = false;
    // 出错的说明，在 io 线程上调，不含凭证。不给就写到标准错误。
    std::function<void(std::string_view)> log{};
};

// 配置不合理时抛 std::invalid_argument。
std::unique_ptr<venues::Gateway> make_gateway(Config config);

} // namespace quant::venues::hyperliquid

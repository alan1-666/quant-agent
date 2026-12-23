#pragma once

// 币安 U 本位永续网关。行为约定见 quant/venues/gateway.hpp。

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "quant/net/endpoint.hpp"
#include "quant/venues/binance/client.hpp"
#include "quant/venues/gateway.hpp"

namespace quant::venues::binance {

struct AccountConfig {
    std::uint32_t account_id{};
    Credentials credentials{};
    // 账户在币安那边应当已经设成这样。启动时核对，不符就不启用这个账户，不替你改。
    bool isolated = false; // false = 全仓
    int leverage = 0;      // 每个品种的杠杆倍数，必填
};

struct Config {
    MarketConfig market{};
    // 主网地址，2026-12-23 对着官方文档核实。测试网是 demo-fapi.binance.com、
    // demo-fstream.binance.com，下单用的 WebSocket API 是 testnet.binancefuture.com。
    net::Endpoint rest{.host = "fapi.binance.com"};
    net::Endpoint stream{.host = "fstream.binance.com"};
    net::Endpoint ws_api{.host = "ws-fapi.binance.com"};
    Channel channel = Channel::Rest;       // 下单、撤单走哪条路
    std::vector<AccountConfig> accounts{}; // 可以为空：只要行情
    // 死人开关：进程没了之后，币安最多过这么久撤掉全部挂单。每隔四分之一续一次，
    // 每个账户每个品种续一次要 10 权重。
    std::chrono::milliseconds countdown{120'000};
};

// 配置不合理抛 std::invalid_argument：品种不是 USDT 本位、账户重复、杠杆没填、
// 死人开关太短或者账户乘品种太多以至于续期要占掉太多权重。
std::unique_ptr<Gateway> make_gateway(Config config);

} // namespace quant::venues::binance

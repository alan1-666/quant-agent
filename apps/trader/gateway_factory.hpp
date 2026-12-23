#pragma once

// 按配置造网关。接入一家新的场所，只改 gateway_factory.cpp 里的 make_gateway。

#include <cstdint>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "common.hpp"
#include "config.hpp"
#include "quant/venues/gateway.hpp"

namespace quant::trader {

struct LiveAccount {
    std::uint32_t account_id{};
    nlohmann::json options; // 配置里这个账户的 gateway 字段，原样
};

// settings.gateway 是种类，settings.options 是这家自己的配置（地址之类），由各家解析、核对。
// live 是这个场所的实盘账户。它是空的就不会有任何凭证传进来，网关只收行情。
// 种类不认识、配置不对，抛 std::invalid_argument。
std::unique_ptr<venues::Gateway> make_gateway(const VenueSettings& settings,
                                              venues::MarketConfig market,
                                              const std::vector<LiveAccount>& live, Clock clock);

} // namespace quant::trader

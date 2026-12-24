#pragma once

// 按配置造网关。接入一家新的场所，只改 gateway_factory.cpp 里的 make_gateway。

#include <cstdint>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "common.hpp"
#include "config.hpp"
#include "quant/venues/gateway.hpp"
#include "venue_config.hpp"

namespace quant::trader {

using LiveAccount = app::AccountOptions; // options 是配置里这个账户的 gateway 字段，原样

// 配置里这个场所的实盘账户。启动和 --check 都从这里过，所以顺便查：跑过模拟盘的不能改成实盘，
// 实盘还没平完下线的不能改成模拟。不对就抛 std::invalid_argument。
std::vector<LiveAccount> live_accounts(const Config& config, core::Venue venue);

// settings.gateway 是种类：fake、binance、hyperliquid、uniswap_v3，要和场所对得上。
// settings.options 和账户的字段见 apps/common/venue_config.hpp。
// live 是这个场所的实盘账户。它是空的就不会有任何凭证传进来，网关只收行情。
// 种类不认识、配置不对，抛 std::invalid_argument。
std::unique_ptr<venues::Gateway> make_gateway(const VenueSettings& settings,
                                              venues::MarketConfig market,
                                              const std::vector<LiveAccount>& live, Clock clock);

// 部署前的检查：配置合不合理，凭证文件读不读得出来。不联网，也不碰正在跑的进程的文件。不对就抛异常。
void check_gateway(const VenueSettings& settings, venues::MarketConfig market,
                   const std::vector<LiveAccount>& live);

} // namespace quant::trader

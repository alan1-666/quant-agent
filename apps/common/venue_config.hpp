#pragma once

// 从 JSON 配置造三家网关的配置。trader 和 risk_guard 共用，字段见 config/trader.example.json
// 和 docs/notes/trader.md。
//
// 凭证不写在配置里，写在单独的文件里，配置只给路径（credentials_file、nodes_file）。
// 文件必须是普通文件、属于当前用户、别人没有任何权限（600 或 400），否则拒绝启动。
// 配置文件会被复制、比对、贴出来问人，凭证混在里面迟早会漏出去。

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "quant/venues/binance/gateway.hpp"
#include "quant/venues/gateway.hpp"
#include "quant/venues/hyperliquid/gateway.hpp"
#include "quant/venues/uniswap_v3/gateway.hpp"

namespace quant::app {

struct AccountOptions {
    std::uint32_t account_id{};
    nlohmann::json options; // 这个账户自己的字段，见下面各函数
};

// 读一个只含 JSON 对象的凭证文件。报错只带路径，不带内容。
nlohmann::json read_secret(const std::string& path);

// 下面三个：配置不对都抛 std::invalid_argument。accounts 为空就只要行情，不读任何凭证。

// options：network 必填，mainnet 或 testnet；channel 可选，rest（默认）或 ws_api；
//          countdown_seconds 可选，死人开关的时长。
// 账户：credentials_file（{"api_key","secret"}）、leverage 必填；isolated 可选。
venues::binance::Config binance_config(const nlohmann::json& options, venues::MarketConfig market,
                                       const std::vector<AccountOptions>& accounts);

// options：network 必填；weight_per_minute、allow_without_dead_man 可选。
// 账户：credentials_file（{"private_key"}，API 钱包的私钥）、master（主账户地址）、leverage 必填；
//       sub_account 可选。
venues::hyperliquid::Config hyperliquid_config(const nlohmann::json& options,
                                               venues::MarketConfig market,
                                               const std::vector<AccountOptions>& accounts);

// options：nodes_file 可选（{"nodes":["https://…"]}，地址里常带密钥，所以也当凭证管），
//          不给就用官方公共节点；journal_dir 有账户时必填；
//          max_funds、max_allowance_quote_units、max_gas_fee_wei、calls_per_second 可选。
// 账户：credentials_file（{"private_key"}）必填。
venues::uniswap_v3::Config uniswap_config(const nlohmann::json& options,
                                          venues::MarketConfig market,
                                          const std::vector<AccountOptions>& accounts);

} // namespace quant::app

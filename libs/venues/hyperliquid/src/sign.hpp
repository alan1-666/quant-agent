#pragma once

// Hyperliquid 的动作（下单、撤单、定时全撤）和签名。
//
// 签的不是 JSON，而是同一个动作的 msgpack 编码，所以字段的顺序也算进哈希：顺序和官方 Python SDK
// 不一样，验签就会算出另一个地址，报「用户不存在」。用 ordered_json 保持写入的顺序，
// msgpack 和 JSON 从同一个对象导出，两边不可能不一致。

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "quant/evm/sign.hpp"
#include "quant/venues/hyperliquid/client.hpp"

namespace quant::venues::hyperliquid {

using Action = nlohmann::ordered_json;

Action order_action(std::span<const WireOrder> orders);
Action cancel_by_cloid_action(std::uint32_t asset, std::uint64_t cl_id);
Action cancel_action(std::span<const std::pair<std::uint32_t, std::uint64_t>> asset_oid);
Action schedule_cancel_action(std::optional<std::int64_t> time_ms); // 空 = 取消定时

evm::U256 action_hash(const Action& action, std::uint64_t nonce,
                      const std::optional<evm::Address>& vault,
                      std::optional<std::int64_t> expires_ms);
// POST /exchange 的正文。
std::string signed_body(const evm::PrivateKey& key, bool mainnet, const Action& action,
                        std::uint64_t nonce, const std::optional<evm::Address>& vault,
                        std::optional<std::int64_t> expires_ms);

} // namespace quant::venues::hyperliquid

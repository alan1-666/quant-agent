#include "sign.hpp"

#include <algorithm>
#include <cstdint>

#include "quant/evm/eip712.hpp"
#include "quant/evm/keccak.hpp"

namespace quant::venues::hyperliquid {

namespace {

void put_u64(evm::Bytes& out, std::uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(v >> shift));
}
// 官方 SDK 把 r、s 当整数写，没有前导 0。
std::string short_hex(const evm::U256& v) {
    std::string s = v.hex();
    s.erase(2, std::min(s.find_first_not_of('0', 2), s.size() - 1) - 2);
    return s;
}

} // namespace

Action order_action(std::span<const WireOrder> orders) {
    Action list = Action::array();
    for (const auto& o : orders) {
        Action w{{"a", o.asset},       {"b", o.buy},
                 {"p", o.price},       {"s", o.size},
                 {"r", o.reduce_only}, {"t", {{"limit", {{"tif", o.ioc ? "Ioc" : "Alo"}}}}}};
        if (o.cl_id)
            w["c"] = cloid_of(*o.cl_id);
        list.push_back(std::move(w));
    }
    return {{"type", "order"}, {"orders", std::move(list)}, {"grouping", "na"}};
}

Action cancel_by_cloid_action(std::uint32_t asset, std::uint64_t cl_id) {
    Action list = Action::array();
    list.push_back({{"asset", asset}, {"cloid", cloid_of(cl_id)}});
    return {{"type", "cancelByCloid"}, {"cancels", std::move(list)}};
}

Action cancel_action(std::span<const std::pair<std::uint32_t, std::uint64_t>> asset_oid) {
    Action list = Action::array();
    for (const auto& [asset, oid] : asset_oid)
        list.push_back({{"a", asset}, {"o", oid}});
    return {{"type", "cancel"}, {"cancels", std::move(list)}};
}

Action schedule_cancel_action(std::optional<std::int64_t> time_ms) {
    Action a{{"type", "scheduleCancel"}};
    if (time_ms)
        a["time"] = *time_ms;
    return a;
}

evm::U256 action_hash(const Action& action, std::uint64_t nonce,
                      const std::optional<evm::Address>& vault,
                      std::optional<std::int64_t> expires_ms) {
    evm::Bytes data = Action::to_msgpack(action);
    put_u64(data, nonce);
    data.push_back(vault ? 1 : 0);
    if (vault)
        data.insert(data.end(), vault->bytes.begin(), vault->bytes.end());
    if (expires_ms) {
        data.push_back(0);
        put_u64(data, static_cast<std::uint64_t>(*expires_ms));
    }
    return evm::keccak256(data);
}

std::string signed_body(const evm::PrivateKey& key, bool mainnet, const Action& action,
                        std::uint64_t nonce, const std::optional<evm::Address>& vault,
                        std::optional<std::int64_t> expires_ms) {
    static const evm::U256 domain = evm::domain_separator(
        {.name = "Exchange", .version = "1", .chain_id = 1337, .verifying_contract = {}});
    const evm::U256 agent = evm::hash_struct("Agent(string source,bytes32 connectionId)",
                                             {evm::keccak256(std::string_view(mainnet ? "a" : "b")),
                                              action_hash(action, nonce, vault, expires_ms)});
    const evm::Signature sig = key.sign(evm::typed_data_hash(domain, agent));

    Action body{{"action", action},
                {"nonce", nonce},
                {"signature", {{"r", short_hex(sig.r)}, {"s", short_hex(sig.s)}, {"v", sig.v()}}},
                {"vaultAddress", nullptr},
                {"expiresAfter", nullptr}};
    if (vault)
        body["vaultAddress"] = evm::to_hex(vault->bytes);
    if (expires_ms)
        body["expiresAfter"] = *expires_ms;
    return body.dump();
}

} // namespace quant::venues::hyperliquid

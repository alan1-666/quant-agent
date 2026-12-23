// 测试名只用英文，原因见 libs/net/test/fake_server.hpp。

#include <cstdint>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "sign.hpp"

using namespace quant;
using namespace quant::venues::hyperliquid;
using json = nlohmann::ordered_json;

namespace {

// 官方 SDK 的测试里公开的那把（tests/signing_test.py）
const evm::PrivateKey& sdk_key() {
    static const auto key = evm::PrivateKey::from_hex(
        "0x0123456789012345678901234567890123456789012345678901234567890123");
    return key;
}

// 从 SDK 生成的正文里取出参数，用我们自己的函数重新拼一遍动作
Action rebuild(const json& a) {
    const std::string type = a["type"];
    if (type == "order") {
        std::vector<WireOrder> orders;
        for (const auto& o : a["orders"]) {
            WireOrder w{.asset = o["a"],
                        .buy = o["b"],
                        .price = o["p"],
                        .size = o["s"],
                        .reduce_only = o["r"],
                        .ioc = o["t"]["limit"]["tif"] == "Ioc"};
            if (o.contains("c"))
                w.cl_id = cl_id_of(o["c"].get<std::string>()).value();
            orders.push_back(w);
        }
        return order_action(orders);
    }
    if (type == "cancelByCloid")
        return cancel_by_cloid_action(
            a["cancels"][0]["asset"],
            cl_id_of(a["cancels"][0]["cloid"].get<std::string>()).value());
    if (type == "cancel") {
        std::vector<std::pair<std::uint32_t, std::uint64_t>> c;
        for (const auto& x : a["cancels"])
            c.emplace_back(x["a"], x["o"]);
        return cancel_action(c);
    }
    return schedule_cancel_action(a.contains("time") ? std::optional<std::int64_t>(a["time"])
                                                     : std::nullopt);
}

TEST(HyperliquidSign, MatchesOfficialSdkByteForByte) {
    std::ifstream in(QUANT_HL_VECTORS);
    std::string line;
    int signs = 0, nums = 0;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string kind;
        words >> kind;
        if (kind == "num") {
            std::int64_t raw = 0;
            int exp = 0;
            std::string text;
            words >> raw >> exp >> text;
            EXPECT_EQ(wire_number(raw, exp), text) << raw << " " << exp;
            ++nums;
            continue;
        }
        bool mainnet = false;
        std::string digest, body;
        words >> mainnet >> digest >> std::ws;
        std::getline(words, body);
        const json want = json::parse(body);
        const std::uint64_t nonce = want["nonce"];
        std::optional<evm::Address> vault;
        std::optional<std::int64_t> expires;
        if (!want["vaultAddress"].is_null())
            vault = evm::Address::parse(want["vaultAddress"].get<std::string>());
        if (!want["expiresAfter"].is_null())
            expires = want["expiresAfter"].get<std::int64_t>();
        const Action action = rebuild(want["action"]);
        EXPECT_EQ(action_hash(action, nonce, vault, expires).hex(), digest);
        EXPECT_EQ(signed_body(sdk_key(), mainnet, action, nonce, vault, expires), body);
        ++signs;
    }
    EXPECT_EQ(signs, 120);
    EXPECT_EQ(nums, 300);
}

TEST(HyperliquidSign, CloidRoundTrip) {
    for (std::uint64_t id : {std::uint64_t{0}, std::uint64_t{1}, ~std::uint64_t{0},
                             std::uint64_t{0x6a2b3c4d00010002}}) {
        EXPECT_EQ(cloid_of(id).size(), 34u);
        EXPECT_EQ(cl_id_of(cloid_of(id)), id);
    }
    // 别人下的单，或者标记后面不是十六进制
    EXPECT_FALSE(cl_id_of("0x00000000000000000000000000000001"));
    EXPECT_FALSE(cl_id_of("0x7175616e740000010000000000000g00"));
    EXPECT_FALSE(cl_id_of("0x7175616e7400000100"));
    EXPECT_FALSE(cl_id_of(""));
}

} // namespace

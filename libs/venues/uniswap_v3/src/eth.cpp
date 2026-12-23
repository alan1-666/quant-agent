#include "eth.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <limits>
#include <stdexcept>

#include "quant/core/fixed.hpp"
#include "quant/evm/abi.hpp"
#include "quant/evm/keccak.hpp"

namespace quant::venues::uniswap_v3 {

using core::Instrument;
using core::kMoneyExp;
using core::kMoneyOne;
using core::Money;
using core::Side;

Int to_int(const U256& v) {
    Int out;
    boost::multiprecision::import_bits(out, v.be.begin(), v.be.end());
    return out;
}
U256 to_u256(const Int& v) {
    std::vector<std::uint8_t> bytes;
    boost::multiprecision::export_bits(v, std::back_inserter(bytes), 8);
    if (bytes.size() > 32)
        throw std::overflow_error("超过 256 位");
    U256 out;
    std::ranges::copy(bytes, out.be.end() - static_cast<std::ptrdiff_t>(bytes.size()));
    return out;
}
std::int64_t to_i64(const Int& v) {
    if (v > std::numeric_limits<std::int64_t>::max())
        throw std::overflow_error("超过 64 位");
    return static_cast<std::int64_t>(v);
}
Int ten_to(int exp) {
    return boost::multiprecision::pow(Int(10), static_cast<unsigned>(exp));
}

// ---- JSON-RPC ----

std::string batch(const std::vector<Call>& calls) {
    std::string out = "[";
    for (const Call& c : calls) {
        if (out.size() > 1)
            out += ',';
        out += R"({"jsonrpc":"2.0","id":)" + std::to_string(c.id) + R"(,"method":")" + c.method +
               R"(","params":)" + c.params + "}";
    }
    return out + "]";
}

std::string quantity(std::uint64_t v) {
    std::array<char, 20> buf{};
    std::snprintf(buf.data(), buf.size(), "0x%llx", static_cast<unsigned long long>(v));
    return buf.data();
}

namespace {
std::string block_tag(std::optional<std::uint64_t> number) {
    return "\"" + (number ? quantity(*number) : "latest") + "\"";
}
} // namespace

Call get_block(std::uint64_t id, std::optional<std::uint64_t> number) {
    return {id, "eth_getBlockByNumber", "[" + block_tag(number) + ",false]"};
}

Call eth_call(std::uint64_t id, const Address& to, const Bytes& data,
              std::optional<std::uint64_t> at) {
    return {id, "eth_call",
            R"([{"to":")" + evm::to_hex(to.bytes) + R"(","data":")" + evm::to_hex(data) + "\"}," +
                block_tag(at) + "]"};
}

Replies::Replies(std::string_view body) {
    try {
        Json doc = parser_.parse(body.data(), body.size());
        auto error_of = [](Json x) -> std::string {
            Json e;
            if (x["error"].get(e) != simdjson::SUCCESS)
                return "";
            std::string_view text;
            if (e["message"].get(text) != simdjson::SUCCESS || text.empty())
                text = "没有说明的错误";
            return std::string(text.substr(0, 300));
        };
        if (doc.is_object()) // 整个批量请求被拒
            throw NodeError("节点拒绝了请求：" + error_of(doc));
        for (Json x : simdjson::dom::array(doc)) {
            const std::uint64_t id = x["id"];
            Reply r{.result = {}, .error = error_of(x)};
            if (r.ok())
                r.result = x["result"];
            if (!replies_.emplace(id, std::move(r)).second)
                throw NodeError("响应里的编号重复");
        }
    } catch (const simdjson::simdjson_error& e) {
        throw NodeError(std::string("响应不是合法的 JSON-RPC：") + e.what());
    }
}

const Reply* Replies::find(std::uint64_t id) const {
    auto it = replies_.find(id);
    return it == replies_.end() ? nullptr : &it->second;
}

Json Replies::at(std::uint64_t id) const {
    const Reply* r = find(id);
    if (!r)
        throw NodeError("响应里缺了一条");
    if (!r->ok())
        throw NodeError("节点报错：" + r->error);
    return r->result;
}

void rethrow_as_node_error() {
    try {
        throw;
    } catch (const NodeError&) {
        throw;
    } catch (const simdjson::simdjson_error& e) {
        throw NodeError(std::string("响应的结构不对：") + e.what());
    } catch (const std::invalid_argument& e) { // 十六进制、地址、ABI 的格式
        throw NodeError(std::string("响应的内容不对：") + e.what());
    } catch (const std::out_of_range& e) {
        throw NodeError(std::string("响应里的数值不合理：") + e.what());
    } catch (const std::overflow_error& e) {
        throw NodeError(std::string("响应里的数值不合理：") + e.what());
    } catch (const std::range_error& e) { // 大整数溢出、减成负数
        throw NodeError(std::string("响应里的数值不合理：") + e.what());
    }
}

U256 hex_word(Json v) {
    return U256::from_hex(std::string_view(v));
}
std::uint64_t hex_u64(Json v) {
    return hex_word(v).to_u64();
}
Bytes hex_bytes(Json v) {
    return evm::from_hex(std::string_view(v));
}
U256 one_word(Json v, std::string_view type) {
    return evm::decode_words(type, hex_bytes(v)).at(0);
}

Header parse_header(Json v) {
    if (v.is_null())
        throw NodeError("节点还没有这个块");
    Header h{
        .number = hex_u64(v["number"]), .time_s = 0, .hash = hex_word(v["hash"]), .base_fee = 0};
    const std::uint64_t time = hex_u64(v["timestamp"]), fee = hex_u64(v["baseFeePerGas"]);
    // 时间后面要乘成纳秒
    if (h.number >= 1ULL << 62 || time == 0 || time > 9'000'000'000 ||
        fee > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::out_of_range("区块头里的数值不合理");
    h.time_s = static_cast<std::int64_t>(time);
    h.base_fee = static_cast<std::int64_t>(fee);
    return h;
}

void check_not_ahead(const Header& h, std::int64_t now_ns) {
    constexpr std::int64_t kMaxAheadS = 15; // 本机的钟和定序器的钟差不了这么多
    if (h.time_s > now_ns / 1'000'000'000 + kMaxAheadS)
        throw NodeError("块的时间比本机的钟还快：节点给错了，或者本机的钟不准");
}

// ---- 池子 ----

Slot0 parse_slot0(Json v) {
    auto w = evm::decode_words("(uint160,int24,uint16,uint16,uint16,uint8,bool)", hex_bytes(v));
    return {to_int(w[0]), static_cast<std::int32_t>(w[1].to_i128())};
}

const U256 kSwapTopic =
    evm::event_topic("Swap(address,address,int256,int256,uint160,uint128,int24)");
const U256 kMintTopic =
    evm::event_topic("Mint(address,address,int24,int24,uint128,uint256,uint256)");
const U256 kBurnTopic = evm::event_topic("Burn(address,int24,int24,uint128,uint256,uint256)");

SwapEvent decode_swap(const Bytes& data) {
    auto w = evm::decode_words("(int256,int256,uint160,uint128,int24)", data);
    return {w[0].to_i128(), w[1].to_i128(), to_int(w[2]), w[3].to_u128(),
            static_cast<std::int32_t>(w[4].to_i128())};
}

std::int64_t price_fixed(const Int& p, const Instrument& i) {
    const Int scale = ten_to(i.price_exp + i.pool.base_decimals - i.pool.quote_decimals);
    const std::int64_t price = to_i64(Int((p * p * scale + (Int(1) << 191)) >> 192));
    if (price <= 0)
        throw std::overflow_error("池内价格小到定点数表示不了");
    return price;
}

// ---- 交易 ----

Bytes swap_data(const SwapParams& p) {
    const bool buy = p.side == Side::Buy;
    // 两个函数的参数排列一样，只是后两个数的含义对调：
    // 买入是 (买到, 最多付)，卖出是 (卖出, 最少收)。
    // 最后一个是价格上限，填 0 表示不设：设了它，合约会只成交一部分，而我们要么全成要么不成。
    const std::string tuple = "((address,address,uint24,address,uint256,uint256,uint160))";
    const Bytes inner = evm::encode_call(
        (buy ? "exactOutputSingle" : "exactInputSingle") + tuple,
        {(buy ? p.quote : p.base).word(), (buy ? p.base : p.quote).word(), U256::of(p.fee_ppm),
         p.recipient.word(), to_u256(p.amount), to_u256(p.limit), U256{}});

    // multicall(uint256 deadline, bytes[] data)，数组里只有一项。libs/evm 不支持动态类型，
    // 这里只有这一个地方用，形状是固定的：
    //   截止时间 | 数组从哪开始 | 数组长度 | 第一项从哪开始 | 第一项的字节数 | 内容，补 0 到整字
    const U256 hash = evm::keccak256("multicall(uint256,bytes[])");
    Bytes out(hash.be.begin(), hash.be.begin() + 4);
    for (std::uint64_t v : {p.deadline_s, std::uint64_t{0x40}, std::uint64_t{1},
                            std::uint64_t{0x20}, std::uint64_t{inner.size()}}) {
        const U256 word = U256::of(v);
        out.insert(out.end(), word.be.begin(), word.be.end());
    }
    out.insert(out.end(), inner.begin(), inner.end());
    out.resize(out.size() + (32 - inner.size() % 32) % 32);
    return out;
}

Int base_units(const Instrument& i, std::int64_t qty) {
    return Int(qty) * ten_to(i.pool.base_decimals - i.qty_exp);
}

Int limit_units(const Instrument& i, const core::OrderRequest& o) {
    const Money value = core::notional(o.price, i.price_exp, o.qty, i.qty_exp);
    const std::int64_t unit = core::pow10(kMoneyExp - i.pool.quote_decimals);
    return Int(o.side == Side::Buy ? core::floor_to_step(value, unit) / unit
                                   : core::ceil_to_step(value, unit) / unit);
}

Quote quote_order(const Instrument& i, const core::OrderRequest& o, const Int& p,
                  const Int& liquidity) {
    if (liquidity == 0)
        return {.too_far = true, .quote_units = 0};
    const auto fee = static_cast<std::uint32_t>(i.taker_fee / 100);
    const Int amount = base_units(i, o.qty);
    const bool buy = o.side == Side::Buy;
    try {
        const sim::univ3::Swap s = buy ? sim::univ3::exact_out(p, liquidity, amount, false, fee)
                                       : sim::univ3::exact_in(p, liquidity, amount, true, fee);
        const Int before = p * p, after = s.price_after * s.price_after;
        const Int moved = before < after ? Int(after - before) : Int(before - after);
        return {.too_far = moved * kMoneyOne > before * i.pool.max_impact,
                .quote_units = buy ? s.in : s.out};
    } catch (const std::domain_error&) { // 流动性不够
        return {.too_far = true, .quote_units = 0};
    } catch (const std::overflow_error&) { // 流动性刚刚够，价格被推到了天上
        return {.too_far = true, .quote_units = 0};
    }
}

Money gas_cost(const Instrument& i, const Int& wei, std::int64_t price) {
    const Int scale = ten_to(i.pool.base_decimals);
    return to_i64(Int((wei * price * ten_to(kMoneyExp - i.price_exp) + scale - 1) / scale));
}

Fill settle(const Instrument& i, Side side, std::int64_t qty, const Int& quote_units) {
    constexpr std::uint32_t kPpm = 1'000'000;
    const auto fee = static_cast<std::uint32_t>(i.taker_fee / 100);
    const bool buy = side == Side::Buy;
    const Int usd = quote_units * ten_to(kMoneyExp - i.pool.quote_decimals);
    const Int unit = Int(qty) * ten_to(kMoneyExp - i.price_exp - i.qty_exp);
    const Int num = buy ? Int(usd * (kPpm - fee)) : Int(usd * kPpm);
    const Int den = buy ? Int(unit * kPpm) : Int(unit * (kPpm - fee));
    Fill f;
    f.price = to_i64(buy ? Int((num + den - 1) / den) : Int(num / den));
    const Money value = core::notional(f.price, i.price_exp, qty, i.qty_exp);
    f.pool_fee = buy ? to_i64(usd) - value : value - to_i64(usd);
    return f;
}

Receipt parse_receipt(Json v, const Address& pool, const Address& recipient) {
    const std::uint64_t status = hex_u64(v["status"]);
    if (status > 1)
        throw std::out_of_range("回执的状态不是 0 或 1");
    Receipt r;
    r.hash = hex_word(v["transactionHash"]);
    r.success = status == 1;
    r.block = hex_u64(v["blockNumber"]);
    r.gas_wei = to_int(hex_word(v["gasUsed"])) * to_int(hex_word(v["effectiveGasPrice"]));
    for (Json log : simdjson::dom::array(v["logs"])) {
        if (Address::parse(std::string_view(log["address"])) != pool)
            continue;
        const simdjson::dom::array topics = log["topics"];
        // topics：事件、调用者、收款人
        if (topics.size() == 3 && hex_word(topics.at(0)) == kSwapTopic &&
            hex_word(topics.at(2)) == recipient.word())
            r.swaps.push_back(decode_swap(hex_bytes(log["data"])));
    }
    return r;
}

} // namespace quant::venues::uniswap_v3

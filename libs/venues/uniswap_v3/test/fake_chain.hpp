#pragma once

// 测试用的本机假链：一个 WETH/USDC 池子、一个路由、几个钱包，外加会出各种毛病的节点。
//
// 交易是真的解开来执行的：从原始字节解 RLP、恢复签名者、按 ABI 取参数、按 v3 的公式算成交。
// 解码都在这里另写一遍，不借被测代码的，这样编码错了能发现。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include "fake_server.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/refdata.hpp"
#include "quant/evm/abi.hpp"
#include "quant/evm/keccak.hpp"
#include "quant/evm/sign.hpp"
#include "quant/evm/tx.hpp"
#include "quant/sim/univ3.hpp"

namespace quant::venues::uniswap_v3::test {

using evm::Address;
using evm::Bytes;
using evm::ByteView;
using evm::U256;
using nlohmann::json;
using sim::univ3::Int;

inline const Address kPool = Address::parse("0xC6962004f452bE9203591991D15f6b388e09E8D0");
inline const Address kRouter = Address::parse("0x68b3465833fb72A70ecDF485E0e4C7bD8665Fc45");
inline const Address kWeth = Address::parse("0x82aF49447D8a07e3bd95BD0d56f35241523fBab1");
inline const Address kUsdc = Address::parse("0xaf88d065e77c8cC2239327C5EDb3A432268e5831");
inline const Address kFactory = Address::parse("0x1F98431c8aD98523631AE4a59f267346ea31F984");
inline constexpr std::uint64_t kChain = 42161;
inline const Int kSqrtPrice("3086000000000000000000000"); // 约 1517 美元

inline core::Instrument weth_usdc() {
    core::Instrument i;
    i.id = 3;
    i.venue = "uniswap_v3_arb";
    i.symbol = "WETHUSDC_500";
    i.kind = core::Kind::Spot;
    i.price_exp = 4;
    i.qty_exp = 4;
    i.tick = 1;
    i.lot = 1;
    i.min_notional = 5 * core::kMoneyOne;
    i.taker_fee = 50'000; // 0.05%
    i.pool = {.base_decimals = 18,
              .quote_decimals = 6,
              .gas_units = 200'000,
              .max_impact = 500'000}; // 0.5%
    return i;
}

inline std::string fixture(const std::string& name) {
    std::ifstream in(std::string(UNISWAP_FIXTURES) + "/" + name);
    if (!in)
        throw std::runtime_error("没有夹具 " + name);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

inline std::string hex_of(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}
inline std::string word_of(const Int& v) {
    return U256::from_dec(v.str()).hex();
}
inline Int int_of(ByteView bytes) {
    Int out;
    if (!bytes.empty())
        boost::multiprecision::import_bits(out, bytes.begin(), bytes.end());
    return out;
}
inline Int int_of(const std::string& hex) {
    return int_of(ByteView(U256::from_hex(hex).be));
}
// 补码
inline std::string signed_word(const Int& v, bool negative) {
    return U256::from_i128(negative ? -static_cast<__int128>(v) : static_cast<__int128>(v)).hex();
}

struct Tx {
    std::uint64_t nonce{}, tip{}, max_fee{}, gas_limit{};
    Address from, to;
    Bytes data;
    U256 hash;
};

// 只认类型 2、access list 为空的。
inline Tx decode_tx(const Bytes& raw) {
    if (raw.empty() || raw[0] != 2)
        throw std::runtime_error("transaction type not supported");
    std::size_t at = 1;
    auto header = [&](bool& list) -> std::size_t { // 返回内容的长度
        const std::uint8_t b = raw.at(at);
        list = b >= 0xc0;
        const int base = list ? 0xc0 : 0x80;
        if (b < 0x80)
            return 1; // 自己就是内容，不往前走
        ++at;
        if (b - base <= 55)
            return static_cast<std::size_t>(b - base);
        std::size_t n = 0;
        for (int k = b - base - 55; k > 0; --k)
            n = n << 8 | raw.at(at++);
        return n;
    };
    bool list = false;
    if (const std::size_t n = header(list); !list || at + n != raw.size())
        throw std::runtime_error("rlp: bad list");
    std::vector<Bytes> f;
    while (at < raw.size()) {
        const std::size_t n = header(list);
        if (at + n > raw.size())
            throw std::runtime_error("rlp: too short");
        f.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(at),
                       raw.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    }
    // 链号 nonce 优先费 最高价 gas上限 收款 金额 数据 [] y r s
    if (f.size() != 12)
        throw std::runtime_error("rlp: wrong field count");
    auto num = [&](std::size_t i) { return static_cast<std::uint64_t>(int_of(f[i])); };
    auto word = [&](std::size_t i) { return U256::from_dec(int_of(f[i]).str()); };
    if (num(0) != kChain)
        throw std::runtime_error("invalid chain id for signer");
    Tx t{.nonce = num(1),
         .tip = num(2),
         .max_fee = num(3),
         .gas_limit = num(4),
         .from = {},
         .to = {},
         .data = f[7],
         .hash = evm::keccak256(raw)};
    std::ranges::copy(f[5], t.to.bytes.begin());
    const U256 signing = evm::signing_hash({.chain_id = kChain,
                                            .nonce = t.nonce,
                                            .max_priority_fee = U256::of(t.tip),
                                            .max_fee = U256::of(t.max_fee),
                                            .gas_limit = t.gas_limit,
                                            .to = t.to,
                                            .value = word(6),
                                            .data = t.data});
    t.from = evm::recover(
        signing, {.r = word(10), .s = word(11), .y_parity = static_cast<std::uint8_t>(num(9))});
    return t;
}

struct FakeChain {
    struct Pool {
        Int sqrt_price;
        unsigned __int128 liquidity{};
        std::int32_t tick{};
    };
    struct Wallet {
        std::uint64_t nonce{};
        Int eth, weth, usdc;
        std::map<Address, Int> allowance; // 哪个代币 → 给路由的额度
    };
    struct Block {
        std::uint64_t number{};
        std::int64_t time_s{};
        std::uint64_t base_fee = 20'000'000;
        std::uint64_t fork = 0;
        Pool pool;
        std::map<Address, Wallet> wallets;
        std::string hash{}; // 空就按编号和分叉号算
    };

    std::map<std::uint64_t, Block> blocks; // 没列出来的，状态和前一个一样，时间按直线算
    std::vector<json> logs;
    std::map<std::string, json> receipts;
    std::vector<Tx> mempool;
    std::uint64_t gas_used = 150'000;
    std::size_t max_logs = 10'000;
    bool log_times = false;
    bool reverse_logs = false;     // 规范没有保证日志的顺序
    std::string force_revert;      // 上链执行时强行回滚
    std::string simulated_revert;  // 模拟时强行回滚
    std::uint64_t min_tip = 0;     // 低于它的一直不打包
    std::optional<Address> frozen; // 这个地址的交易一直不打包
    std::int64_t behind_s = 0;     // 链的时间比本机慢多少，留出往前跳的余地

    Block& head() { return blocks.rbegin()->second; }
    Wallet& wallet(const Address& a) { return head().wallets[a]; }

    // 时间从 time_s 开始的一条新链。
    void genesis(std::int64_t time_s, const Int& sqrt_price,
                 unsigned __int128 liquidity = static_cast<unsigned __int128>(1) << 60) {
        Block b{.number = 10'000'000,
                .time_s = time_s,
                .pool = {sqrt_price, liquidity, 0},
                .wallets = {}};
        b.pool.tick = tick_of(sqrt_price);
        blocks.emplace(b.number, b);
    }
    static std::int32_t tick_of(const Int& p) {
        const double ratio = static_cast<double>(p) / std::pow(2.0, 96);
        return static_cast<std::int32_t>(std::floor(2 * std::log(ratio) / std::log(1.0001)));
    }

    Block at(std::uint64_t n) const {
        auto next = blocks.lower_bound(n);
        if (next == blocks.end())
            throw std::out_of_range("block");
        if (next->first == n)
            return next->second;
        Block b = next->second;
        b.hash.clear();
        b.number = n;
        if (next == blocks.begin()) { // 夹具之前的块：每秒 4 个
            b.time_s -= static_cast<std::int64_t>((next->first - n) / 4);
            return b;
        }
        const Block& prev = std::prev(next)->second;
        const auto span = static_cast<std::int64_t>(next->first - prev.number);
        b = prev;
        b.hash.clear();
        b.number = n;
        b.time_s +=
            (next->second.time_s - prev.time_s) * static_cast<std::int64_t>(n - prev.number) / span;
        return b;
    }

    json header(const Block& b) const {
        const std::string hash =
            b.hash.empty()
                ? evm::keccak256("block " + std::to_string(b.number) + " " + std::to_string(b.fork))
                      .hex()
                : b.hash;
        return {{"number", hex_of(b.number)},
                {"hash", hash},
                {"timestamp", hex_of(static_cast<std::uint64_t>(b.time_s))},
                {"baseFeePerGas", hex_of(b.base_fee)}};
    }

    // ---- 执行 ----

    json swap_log(const Address& to, const Pool& after, const Int& a0, bool neg0, const Int& a1,
                  bool neg1, std::uint64_t block) const {
        return {
            {"address", evm::to_hex(kPool.bytes)},
            {"topics",
             {evm::event_topic("Swap(address,address,int256,int256,uint160,uint128,int24)").hex(),
              kRouter.word().hex(), to.word().hex()}},
            {"data", signed_word(a0, neg0) + signed_word(a1, neg1).substr(2) +
                         word_of(after.sqrt_price).substr(2) +
                         U256::of(after.liquidity).hex().substr(2) +
                         U256::from_i128(after.tick).hex().substr(2)},
            {"blockNumber", hex_of(block)},
            {"logIndex", hex_of(logs.size())},
            {"removed", false}};
    }

    // 执行一笔调用，改 b，返回日志。失败抛 runtime_error，内容是回滚原因。
    std::vector<json> run(Block& b, const Address& from, const Address& to,
                          const Bytes& data) const {
        auto word = [&](std::size_t from_byte, std::size_t i) {
            if (data.size() < from_byte + 32 * (i + 1))
                throw std::runtime_error("bad calldata");
            return int_of(ByteView(data).subspan(from_byte + 32 * i, 32));
        };
        auto address = [&](const Address& a) { return int_of(ByteView(a.word().be)); };
        auto selected = [&](std::size_t from_byte, std::string_view signature) {
            return data.size() >= from_byte + 4 &&
                   std::ranges::equal(ByteView(data).subspan(from_byte, 4),
                                      evm::selector(signature));
        };
        Wallet& w = b.wallets[from];
        if (to == kWeth || to == kUsdc) {
            if (!selected(0, "approve(address,uint256)") || word(4, 0) != address(kRouter))
                throw std::runtime_error("bad token call");
            w.allowance[to] = word(4, 1);
            return {};
        }
        if (to != kRouter || data.size() % 32 != 4 ||
            !std::ranges::equal(
                ByteView(data).subspan(0, 4),
                ByteView(evm::keccak256("multicall(uint256,bytes[])").be).subspan(0, 4)))
            throw std::runtime_error("bad router call");
        if (Int(b.time_s) > word(4, 0))
            throw std::runtime_error("Transaction too old");
        if (word(4, 1) != 0x40 || word(4, 2) != 1 || word(4, 3) != 0x20 || word(4, 4) != 4 + 7 * 32)
            throw std::runtime_error("bad multicall");
        const std::size_t inner = 4 + 5 * 32;
        const std::string tuple = "((address,address,uint24,address,uint256,uint256,uint160))";
        const bool buy = selected(inner, "exactOutputSingle" + tuple);
        if (!buy && !selected(inner, "exactInputSingle" + tuple))
            throw std::runtime_error("bad selector");
        auto arg = [&](std::size_t i) { return word(inner + 4, i); };
        if (arg(0) != address(buy ? kUsdc : kWeth) || arg(1) != address(buy ? kWeth : kUsdc) ||
            arg(2) != 500 || arg(3) != address(from) || arg(6) != 0)
            throw std::runtime_error("bad params");
        const Int l = b.pool.liquidity;
        const sim::univ3::Swap s =
            buy ? sim::univ3::exact_out(b.pool.sqrt_price, l, arg(4), false, 500)
                : sim::univ3::exact_in(b.pool.sqrt_price, l, arg(4), true, 500);
        if (buy ? s.in > arg(5) : s.out < arg(5))
            throw std::runtime_error(buy ? "Too much requested" : "Too little received");
        Int& pay = buy ? w.usdc : w.weth;
        Int& allowed = w.allowance[buy ? kUsdc : kWeth];
        if (pay < s.in || allowed < s.in)
            throw std::runtime_error("STF");
        pay -= s.in;
        allowed -= s.in;
        (buy ? w.weth : w.usdc) += s.out;
        b.pool.sqrt_price = s.price_after;
        b.pool.tick = tick_of(s.price_after);
        return {
            swap_log(from, b.pool, buy ? s.out : s.in, buy, buy ? s.in : s.out, !buy, b.number)};
    }

    // 别人的一笔兑换，改变池子的价格。
    void foreign_swap(bool up, std::int64_t milli_weth) {
        Block& b = head();
        const Int amount = Int(milli_weth) * boost::multiprecision::pow(Int(10), 15);
        const sim::univ3::Swap s =
            up ? sim::univ3::exact_out(b.pool.sqrt_price, Int(b.pool.liquidity), amount, false, 500)
               : sim::univ3::exact_in(b.pool.sqrt_price, Int(b.pool.liquidity), amount, true, 500);
        b.pool.sqrt_price = s.price_after;
        b.pool.tick = tick_of(s.price_after);
        logs.push_back(
            swap_log(kFactory, b.pool, up ? s.out : s.in, up, up ? s.in : s.out, !up, b.number));
    }

    // 有人在 [lower, upper) 里加流动性。包含现在的价格才影响池子。
    void mint(std::int32_t lower, std::int32_t upper, std::uint64_t amount) {
        Block& b = head();
        if (lower <= b.pool.tick && b.pool.tick < upper)
            b.pool.liquidity += amount;
        const auto word = [](std::int64_t v) { return U256::from_i128(v).hex(); };
        logs.push_back(
            {{"address", evm::to_hex(kPool.bytes)},
             {"topics",
              {evm::event_topic("Mint(address,address,int24,int24,uint128,uint256,uint256)").hex(),
               kRouter.word().hex(), word(lower), word(upper)}},
             {"data", kRouter.word().hex() + U256::of(amount).hex().substr(2) + word(1).substr(2) +
                          word(1).substr(2)},
             {"blockNumber", hex_of(b.number)},
             {"logIndex", hex_of(logs.size())},
             {"removed", false}});
    }

    // 出一个新块。advance_s 为空就用现在的时间。
    void mine(std::optional<std::int64_t> advance_s = {}) {
        Block b = head();
        ++b.number;
        b.hash.clear();
        b.time_s = advance_s ? b.time_s + *advance_s
                             : std::max(b.time_s, core::utc_now_ns() / 1'000'000'000 - behind_s);
        for (bool more = true; more;) {
            more = false;
            // 同一个 nonce 的几笔里，出价高的先进
            std::ranges::stable_sort(mempool, std::ranges::greater{}, &Tx::tip);
            for (std::size_t i = 0; i < mempool.size(); ++i) {
                const Tx t = mempool[i];
                Wallet& w = b.wallets[t.from];
                if (t.nonce < w.nonce) {
                    mempool.erase(mempool.begin() + static_cast<std::ptrdiff_t>(i--));
                    continue;
                }
                if (t.nonce > w.nonce || t.max_fee < b.base_fee || t.tip < min_tip ||
                    t.from == frozen)
                    continue;
                mempool.erase(mempool.begin() + static_cast<std::ptrdiff_t>(i));
                w.nonce += 1;
                w.eth -= Int(gas_used) * b.base_fee;
                json receipt{{"transactionHash", t.hash.hex()},
                             {"blockNumber", hex_of(b.number)},
                             {"gasUsed", hex_of(gas_used)},
                             {"effectiveGasPrice", hex_of(b.base_fee)},
                             {"status", "0x0"},
                             {"logs", json::array()}};
                Block trial = b;
                try {
                    if (!force_revert.empty())
                        throw std::runtime_error(force_revert);
                    for (const json& log : run(trial, t.from, t.to, t.data)) {
                        logs.push_back(log);
                        receipt["logs"].push_back(log);
                    }
                    b = trial;
                    receipt["status"] = "0x1";
                } catch (const std::runtime_error&) { // 回滚：只扣 gas
                }
                receipts[t.hash.hex()] = receipt;
                more = true;
                break;
            }
        }
        blocks.emplace(b.number, b);
    }

    std::string submit(const Bytes& raw) {
        const Tx t = decode_tx(raw);
        const Wallet& w = head().wallets[t.from];
        if (t.nonce < w.nonce)
            throw std::runtime_error("nonce too low");
        if (w.eth < Int(t.gas_limit) * t.max_fee)
            throw std::runtime_error("insufficient funds for gas * price + value");
        if (t.max_fee < head().base_fee)
            throw std::runtime_error("max fee per gas less than block base fee");
        for (Tx& old : mempool)
            if (old.from == t.from && old.nonce == t.nonce) {
                if (old.hash == t.hash)
                    throw std::runtime_error("already known");
                if (t.max_fee * 10 < old.max_fee * 11 || t.tip <= old.tip)
                    throw std::runtime_error("replacement transaction underpriced");
                old = t; // 真节点只留出价高的那个
                return t.hash.hex();
            }
        mempool.push_back(t);
        return t.hash.hex();
    }

    // ---- 真实事件的夹具 ----

    void load_events() {
        const json doc = json::parse(fixture("events.json"));
        logs = doc["logs"].get<std::vector<json>>();
        for (const json& h : doc["headers"]) {
            auto num = [&](const char* k) {
                return U256::from_hex(h[k].get<std::string>()).to_u64();
            };
            blocks[num("number")] = {.number = num("number"),
                                     .time_s = static_cast<std::int64_t>(num("timestamp")),
                                     .base_fee = num("baseFeePerGas"),
                                     .pool = {},
                                     .wallets = {},
                                     .hash = h["hash"]};
        }
        rebuild_pool();
    }
    // 按日志把每个块之后的池子状态算出来。
    void rebuild_pool() {
        const auto swap =
            evm::event_topic("Swap(address,address,int256,int256,uint160,uint128,int24)").hex();
        const auto mint =
            evm::event_topic("Mint(address,address,int24,int24,uint128,uint256,uint256)").hex();
        // 第一笔兑换之前的状态没有人看，但价格不能是 0
        Pool p{Int(1) << 81, 0, 0};
        std::size_t i = 0;
        for (auto& [number, b] : blocks) {
            for (; i < logs.size() && int_of(logs[i]["blockNumber"].get<std::string>()) <= number;
                 ++i) {
                const json& log = logs[i];
                const std::string data = log["data"];
                auto word = [&](std::size_t k) { return "0x" + data.substr(2 + 64 * k, 64); };
                auto tick = [](const std::string& hex) {
                    return static_cast<std::int32_t>(U256::from_hex(hex).to_i128());
                };
                if (log["topics"][0] == swap) {
                    p = {int_of(word(2)), U256::from_hex(word(3)).to_u128(), tick(word(4))};
                } else if (tick(log["topics"][2]) <= p.tick && p.tick < tick(log["topics"][3])) {
                    const bool in = log["topics"][0] == mint;
                    const auto n = U256::from_hex(word(in ? 1 : 0)).to_u128();
                    p.liquidity += in ? n : -n;
                }
            }
            b.pool = p;
        }
    }
};

// 一个节点。毛病都是单个节点自己的，链只有一条。
struct FakeNode {
    enum class Send : std::uint8_t {
        Normal,
        LoseReply,   // 收下了，但连接断了
        Swallow,     // 没收下，连接也断了
        ServerError, // 收下了，但回的是 HTTP 500
        SentTwice,   // 服务商自己重试了一次：第一次已经上链，回的是第二次的报错
    };

    FakeChain& chain;
    bool down = false;                        // 一律 HTTP 500
    bool rate_limited = false;                // 一律 HTTP 429
    std::uint64_t lag = 0;                    // 落后几个块
    std::int64_t ahead_s = 0;                 // 说的块时间快多少
    std::string read_error;                   // 除了发交易，什么都报这个错
    std::optional<std::uint64_t> stale_nonce; // nonce 停在这里
    Address pool_factory = kFactory;
    Send send = Send::Normal;
    std::string send_error;                                // 发交易时报这个错
    bool hide_receipts = false;                            // 说还没有
    bool omit_receipts = false;                            // 批量响应里干脆少了这几条
    std::function<void(const std::string& method)> before; // 每个调用执行之前
    std::map<std::string, int> count;                      // 每种调用来了几次
    int requests = 0;
    bool drop = false; // 这次请求不回答，直接断开
    bool fail = false; // 这次请求照做，但回 HTTP 500

    explicit FakeNode(FakeChain& c) : chain(c) {}

    json one(const std::string& method, const json& params) {
        const std::uint64_t latest = chain.head().number - lag;
        auto block_of = [&](const json& tag) {
            if (tag == "latest" || tag == "pending")
                return latest;
            const auto n = static_cast<std::uint64_t>(int_of(tag.get<std::string>()));
            if (n > latest)
                throw std::runtime_error("block range extends beyond current head block");
            return n;
        };
        if (method == "eth_chainId")
            return hex_of(kChain);
        if (method == "eth_getCode")
            return Address::parse(params[0].get<std::string>()) == kRouter ? "0x6001" : "0x";
        if (method == "eth_getBlockByNumber") {
            if (params[0] != "latest" &&
                int_of(params[0].get<std::string>()) > chain.head().number - lag)
                return nullptr;
            FakeChain::Block b = chain.at(block_of(params[0]));
            b.time_s += ahead_s;
            return chain.header(b);
        }
        if (method == "eth_getTransactionCount") {
            const Address who = Address::parse(params[0].get<std::string>());
            FakeChain::Block b = chain.at(latest);
            std::uint64_t n = stale_nonce.value_or(b.wallets[who].nonce);
            if (params[1] == "pending")
                for (const Tx& t : chain.mempool)
                    if (t.from == who)
                        n = std::max(n, t.nonce + 1);
            return hex_of(n);
        }
        if (method == "eth_getBalance") {
            FakeChain::Block b = chain.at(latest);
            const Int eth = b.wallets[Address::parse(params[0].get<std::string>())].eth;
            return hex_of(static_cast<std::uint64_t>(eth));
        }
        if (method == "eth_getTransactionReceipt") {
            auto it = chain.receipts.find(params[0].get<std::string>());
            if (it == chain.receipts.end() || hide_receipts ||
                (lag > 0 && int_of(it->second["blockNumber"].get<std::string>()) > latest))
                return nullptr;
            return it->second;
        }
        if (method == "eth_getLogs") {
            const std::uint64_t from = block_of(params[0]["fromBlock"]),
                                to = block_of(params[0]["toBlock"]);
            json out = json::array();
            for (const json& log : chain.logs) {
                const auto n =
                    static_cast<std::uint64_t>(int_of(log["blockNumber"].get<std::string>()));
                if (n < from || n > to)
                    continue;
                out.push_back(log);
                out.back()["blockTimestamp"] =
                    chain.log_times ? hex_of(static_cast<std::uint64_t>(chain.at(n).time_s))
                                    : "0x0";
            }
            if (out.size() > chain.max_logs)
                throw std::runtime_error("logs matched by query exceeds limit of " +
                                         std::to_string(chain.max_logs));
            if (chain.reverse_logs)
                std::reverse(out.begin(), out.end());
            return out;
        }
        if (method == "eth_sendRawTransaction") {
            if (send == Send::Swallow) {
                drop = true;
                return nullptr;
            }
            if (!send_error.empty())
                throw std::runtime_error(send_error);
            const std::string hash = chain.submit(evm::from_hex(params[0].get<std::string>()));
            drop = send == Send::LoseReply;
            fail = send == Send::ServerError;
            if (send == Send::SentTwice) {
                chain.mine();
                chain.submit(evm::from_hex(params[0].get<std::string>()));
            }
            return hash;
        }
        if (method == "eth_call" || method == "eth_estimateGas") {
            const json& tx = params[0];
            const Address to = Address::parse(tx["to"].get<std::string>());
            const Bytes data = evm::from_hex(tx["data"].get<std::string>());
            FakeChain::Block b = chain.at(params.size() > 1 ? block_of(params[1]) : latest);
            if (tx.contains("from")) {
                try {
                    if (!chain.simulated_revert.empty())
                        throw std::runtime_error(chain.simulated_revert);
                    chain.run(b, Address::parse(tx["from"].get<std::string>()), to, data);
                } catch (const std::runtime_error& e) {
                    throw std::runtime_error(std::string("execution reverted: ") + e.what());
                }
                return method == "eth_call" ? "0x" : hex_of(chain.gas_used);
            }
            return view(b, to, data);
        }
        throw std::runtime_error("the method " + method + " does not exist");
    }

    std::string view(FakeChain::Block& b, const Address& to, const Bytes& data) const {
        auto is = [&](std::string_view signature) {
            return std::ranges::equal(ByteView(data).subspan(0, 4), evm::selector(signature));
        };
        auto who = [&] {
            if (data.size() < 36)
                throw std::runtime_error("execution reverted");
            Address a;
            std::ranges::copy(ByteView(data).subspan(16, 20), a.bytes.begin());
            return a;
        };
        if (to == kPool) {
            if (is("token0()"))
                return kWeth.word().hex();
            if (is("token1()"))
                return kUsdc.word().hex();
            if (is("fee()"))
                return word_of(500);
            if (is("liquidity()"))
                return U256::of(b.pool.liquidity).hex();
            if (is("slot0()"))
                return word_of(b.pool.sqrt_price) + U256::from_i128(b.pool.tick).hex().substr(2) +
                       word_of(1).substr(2) + word_of(1).substr(2) + word_of(1).substr(2) +
                       word_of(0).substr(2) + word_of(1).substr(2);
        }
        if ((to == kPool || to == kRouter) && is("factory()"))
            return (to == kPool ? pool_factory : kFactory).word().hex();
        if (to == kWeth || to == kUsdc) {
            if (is("decimals()"))
                return word_of(to == kWeth ? 18 : 6);
            FakeChain::Wallet& w = b.wallets[who()];
            if (is("balanceOf(address)"))
                return word_of(to == kWeth ? w.weth : w.usdc);
            if (is("allowance(address,address)"))
                return word_of(w.allowance[to]);
        }
        throw std::runtime_error("execution reverted");
    }

    std::string handle(const std::string& body) {
        ++requests;
        json out = json::array();
        for (const json& call : json::parse(body)) {
            const std::string method = call["method"];
            ++count[method];
            if (before)
                before(method);
            if (omit_receipts && method == "eth_getTransactionReceipt")
                continue;
            json reply{{"jsonrpc", "2.0"}, {"id", call["id"]}};
            try {
                if (!read_error.empty() && method != "eth_sendRawTransaction")
                    throw std::runtime_error(read_error);
                reply["result"] = one(method, call["params"]);
            } catch (const std::runtime_error& e) {
                reply["error"] = {{"code", -32000}, {"message", e.what()}};
            }
            out.push_back(std::move(reply));
        }
        return out.dump();
    }

    // 给 net::test::Server 用的脚本。节点要活得比服务器久。
    net::test::Server::Script script() {
        return [this](net::Stream& s, int) -> net::asio::awaitable<void> {
            namespace http = boost::beast::http;
            boost::beast::flat_buffer buffer;
            for (;;) {
                http::request<http::string_body> req;
                co_await http::async_read(s, buffer, req, net::asio::use_awaitable);
                std::string text = down || rate_limited ? "oops" : handle(req.body());
                if (std::exchange(drop, false))
                    co_return;
                const bool error = std::exchange(fail, false) || down;
                requests += rate_limited ? 1 : 0;
                text = std::string("HTTP/1.1 ") +
                       (rate_limited ? "429 Too Many Requests\r\nRetry-After: 60"
                        : error      ? "500 Error"
                                     : "200 OK") +
                       "\r\nContent-Length: " + std::to_string(text.size()) + "\r\n\r\n" + text;
                co_await net::asio::async_write(s, net::asio::buffer(text),
                                                net::asio::use_awaitable);
            }
        };
    }
};

} // namespace quant::venues::uniswap_v3::test

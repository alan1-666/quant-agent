#pragma once

// 内部头：和节点说话用的编码、解码，以及价格和手续费的换算。都是纯函数。

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simdjson.h>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/evm/types.hpp"
#include "quant/sim/univ3.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"

namespace quant::venues::uniswap_v3 {

using evm::Address;
using evm::Bytes;
using evm::U256;
using sim::univ3::Int;
using Json = simdjson::dom::element;

Int to_int(const U256& v);
U256 to_u256(const Int& v);        // 放不下抛 std::overflow_error
std::int64_t to_i64(const Int& v); // 同上
Int ten_to(int exp);               // 10 的 exp 次方

// ---- JSON-RPC ----

struct Call {
    std::uint64_t id{}; // 响应里原样带回来
    std::string method;
    std::string params; // JSON 数组
};
std::string batch(const std::vector<Call>& calls);

std::string quantity(std::uint64_t v);                                 // 0x 开头，没有前导 0
Call get_block(std::uint64_t id, std::optional<std::uint64_t> number); // 空就是最新的
// at 为空就是最新的块。
Call eth_call(std::uint64_t id, const Address& to, const Bytes& data,
              std::optional<std::uint64_t> at = {});

struct Reply {
    Json result;
    std::string error{}; // 节点报的错，空就是没错
    bool ok() const { return error.empty(); }
};

// 一份批量响应。result 指向这里面的内存，不能比它活得久。
class Replies {
public:
    explicit Replies(std::string_view body); // 不是合法的批量响应，抛 NodeError
    const Reply* find(std::uint64_t id) const;
    Json at(std::uint64_t id) const; // 缺了，或者节点报错，抛 NodeError
    const std::map<std::uint64_t, Reply>& all() const { return replies_; }

private:
    simdjson::dom::parser parser_;
    std::map<std::uint64_t, Reply> replies_;
};

// 解析节点给的内容时，格式不对会冒出好几种异常（JSON 结构、十六进制、ABI、数值溢出）。
// 在 catch (...) 里调它：认得的都换成 NodeError 抛出去，不认得的原样抛。
[[noreturn]] void rethrow_as_node_error();

U256 hex_word(Json v);
std::uint64_t hex_u64(Json v);
Bytes hex_bytes(Json v);
U256 one_word(Json v, std::string_view type); // eth_call 只返回一个值的

struct Header {
    std::uint64_t number{};
    std::int64_t time_s{};
    U256 hash;
    std::int64_t base_fee{};
};
Header parse_header(Json v); // null（节点还没有这个块）抛 NodeError
// 块的时间不可能比现在快这么多，快了就是节点给错了，抛 NodeError。放过它的话，
// 一次错误的回答就能让 K 线提前收盘、让没过期的交易被当成过期。
void check_not_ahead(const Header& h, std::int64_t now_ns);

// ---- 池子 ----

struct Slot0 {
    Int sqrt_price;
    std::int32_t tick{};
    friend bool operator==(const Slot0&, const Slot0&) = default;
};
Slot0 parse_slot0(Json v);

extern const U256 kSwapTopic, kMintTopic, kBurnTopic;
struct SwapEvent {
    __int128 amount0{}, amount1{}; // 池子收进为正
    Int sqrt_price;
    unsigned __int128 liquidity{};
    std::int32_t tick{};
};
SwapEvent decode_swap(const Bytes& data);

// 池内价格换成定点数，和 bars.py 的 price_fixed 一样只取一次最近值。结果不是正数抛
// std::overflow_error。
std::int64_t price_fixed(const Int& sqrt_price, const core::Instrument& i);

// ---- 交易 ----

// 买入：指定买到 amount 个基础币，最多付 limit。卖出：指定卖 amount 个基础币，最少收 limit。
// 外面套一层 multicall，因为 SwapRouter02 的兑换函数自己没有截止时间。
struct SwapParams {
    core::Side side{};
    Address base, quote, recipient;
    std::uint32_t fee_ppm{};
    Int amount, limit;
    std::uint64_t deadline_s{};
};
Bytes swap_data(const SwapParams& p);

// 订单 → 链上的数量。限额往保护我们的方向取整：最多付的往下，最少收的往上。
Int base_units(const core::Instrument& i, std::int64_t qty);
Int limit_units(const core::Instrument& i, const core::OrderRequest& o);

// 照当前的池子算，这张单会怎样。口径同 libs/sim。
struct Quote {
    bool too_far = false; // 冲击超过上限，或者流动性不够
    Int quote_units;      // 要付或者能收到的计价币
};
Quote quote_order(const core::Instrument& i, const core::OrderRequest& o, const Int& sqrt_price,
                  const Int& liquidity);

// gas 费折成计价币，向上取整。price 是这笔交易之前的池内价格。
core::Money gas_cost(const core::Instrument& i, const Int& wei, std::int64_t price);

// 实际付出或收到的计价币 → 成交均价和手续费。均价不含池子手续费，往不利的方向取整，
// 差额全部归进手续费，所以「均价 × 数量 ± 手续费」一定等于链上真实的现金变动。同 Sim::quote。
struct Fill {
    std::int64_t price{};
    core::Money pool_fee{};
};
Fill settle(const core::Instrument& i, core::Side side, std::int64_t qty, const Int& quote_units);

struct Receipt {
    U256 hash;
    bool success{};
    std::uint64_t block{};
    Int gas_wei;                  // 实际花的 gas 费
    std::vector<SwapEvent> swaps; // 这个池子上、收款人是 recipient 的
};
Receipt parse_receipt(Json v, const Address& pool, const Address& recipient);

} // namespace quant::venues::uniswap_v3

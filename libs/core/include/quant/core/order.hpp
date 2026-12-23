#pragma once

// 下单请求和回报。实盘、模拟盘、回测用同一组类型：成交模型只是把「交易所」换掉。

#include <cstdint>
#include <type_traits>

#include "quant/core/fixed.hpp"

namespace quant::core {

enum class Side : std::uint8_t { Buy, Sell };

enum class OrderKind : std::uint8_t {
    PostOnly, // 只挂单：会立刻成交的话直接拒绝。一直挂到成交或被撤
    Ioc,      // 立刻成交、剩余撤销。price 是保护价：买单最多付这个价，卖单最少收这个价
};

struct OrderRequest {
    std::uint64_t cl_id{}; // 我们自己编的订单号
    std::uint32_t instrument_id{};
    Side side{};
    OrderKind kind{};
    std::int64_t price{}; // raw
    std::int64_t qty{};   // raw，正数
    // 这张单只会让持仓变小。网关要带上交易所的只减仓标记：本地持仓万一和交易所不一样，也不会平过头。
    // 成交模型只有一处看它：池子的单笔冲击上限不拦带它的卖单（熔断平仓）。回测从不给现货单带。
    bool reduce_only{};
};

// PartiallyFilled 和 Filled 的回报都带这一笔成交的价格和数量（不是累计）。
enum class OrderStatus : std::uint8_t { New, Rejected, PartiallyFilled, Filled, Canceled };

enum class RejectReason : std::uint8_t {
    None,
    UnknownInstrument,
    DuplicateId,
    BadPrice, // 不是 tick 的整数倍，或者不是正数
    BadQty,   // 不是 lot 的整数倍，或者不是正数
    BelowMinNotional,
    WouldCross,        // 只挂单的订单会立刻成交
    UnknownOrder,      // 撤一个不存在的订单
    InsufficientFunds, // 现货：买入超过手里的现金，或者卖出超过持仓
    ImpactTooLarge,    // 池子：这一笔会把价格推得太远
    PoolHasNoBook,     // 池子没有挂单，只能直接兑换
};

struct ExecReport {
    std::int64_t ts_ns{};
    std::uint64_t cl_id{};
    std::uint32_t instrument_id{};
    OrderStatus status{};
    RejectReason reason{};
    Side side{};
    bool is_maker{};
    std::int64_t fill_price{}; // raw；只有成交回报里有意义
    std::int64_t fill_qty{};   // raw
    Money fee{};               // 正数是付出，负数是返佣
    friend bool operator==(const ExecReport&, const ExecReport&) = default;
};

static_assert(std::is_trivially_copyable_v<OrderRequest> &&
              std::is_trivially_copyable_v<ExecReport>);

} // namespace quant::core

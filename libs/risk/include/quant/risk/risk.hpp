#pragma once

// 事前风控：每一笔订单发出去之前同步检查（架构文档 §6.1 第 1 层）。
// check 是纯函数：结果只取决于传进来的限额、当时的事实和订单本身，不读时间、不改状态。

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "quant/core/order.hpp"
#include "quant/core/refdata.hpp"

namespace quant::risk {

using core::Money;

// 熔断状态，越往后越严。前四个降级自动、恢复只能人工；最后一个自动进出。
enum class CircuitState : std::uint8_t {
    Active,
    ReduceOnly, // 只许减仓
    Halted,     // 撤掉所有挂单，不开新单
    Flatten,    // 撤单并立即平仓
    // 场所连不上：什么都不发，撤单也不发，发了也不知道结果。排在 Flatten 后面，
    // 因为这时平仓单同样发不出去；恢复后露出原来的状态，该平的接着平。
    Unavailable,
};

// 一个订单同时落在几个范围（策略、子账户、交易所、全局）时，取最严的。
constexpr CircuitState strictest(CircuitState a, CircuitState b) {
    return a > b ? a : b;
}

enum class Verdict : std::uint8_t {
    Ok,
    Halted,          // 当前状态不许下单（停机，或场所不可用）
    ReduceOnly,      // 当前状态只许减仓，而这张单会加仓
    NotWhitelisted,  // 品种不在白名单里
    NoMarketData,    // 还没有标记价格
    StaleMarketData, // 行情太旧，只许减仓
    OrderTooLarge,   // 单笔名义或数量超限
    PriceOutOfBand,  // 限价偏离标记价太远
    InstrumentLimit, // 成交后这个品种的仓位超限
    StrategyLimit,   // 成交后策略的总敞口超限
    AccountLimit,    // 成交后账户的总敞口超限
    LeverageLimit,   // 成交后杠杆超限
    StrategyRate,    // 策略下单太频繁
    VenueRate,       // 这家交易所下单太频繁
};

struct InstrumentLimits {
    Money max_order_notional{};
    std::int64_t max_order_qty{}; // 数量 raw
    Money max_position_notional{};
};

struct Limits {
    std::unordered_map<std::uint32_t, InstrumentLimits>
        instruments;            // 白名单：不在里面的品种不许交易
    std::int64_t price_band{};  // 限价最多偏离标记价这么多，10^-8（0.02 = 2%）
    Money strategy_max_gross{}; // 策略所有品种的名义价值绝对值之和
    Money account_max_gross{};
    std::int64_t max_leverage_bp{}; // 总敞口 ÷ 权益的上限，万分之一：10000 = 1 倍
    int strategy_orders_per_window{};
    int venue_orders_per_window{};
    std::int64_t stale_after_ns{}; // 行情超过这么久没更新，只许减仓
    int max_consecutive_rejects{}; // 连续被拒这么多次，策略切 ReduceOnly
};

// 检查时的事实，由调用方（oms）填。
struct Context {
    const core::Instrument* instrument{};
    std::int64_t now_ns{};
    CircuitState state{};
    std::int64_t mark_price{}; // raw；0 表示还没有
    std::int64_t market_ts_ns{};
    bool stale{};                // 行情源自己说陈旧了，不等 stale_after_ns
    std::int64_t position{};     // 这个品种当前的持仓，带符号
    std::int64_t open_buy_qty{}; // 这个品种其他还活着的买单的未成交量
    std::int64_t open_sell_qty{};
    Money strategy_gross_other{}; // 策略在其他品种上的敞口
    Money account_gross_other{};  // 账户在其他品种、其他策略上的敞口
    Money equity{};
    int strategy_orders_in_window{}; // 窗口内已经发出的订单数
    int venue_orders_in_window{};
};

// 最近一段时间发出的订单。几个 Oms 共用一家场所时共用一个，场所级的频率就是合起来数的。
class OrderWindow {
public:
    explicit OrderWindow(std::int64_t length_ns) : length_ns_(length_ns) {}
    void add(std::int64_t now_ns) { sent_.push_back(now_ns); }
    int count(std::int64_t now_ns) {
        auto alive = sent_.begin();
        while (alive != sent_.end() && now_ns - *alive >= length_ns_)
            ++alive;
        sent_.erase(sent_.begin(), alive);
        return static_cast<int>(sent_.size());
    }
    // 最早什么时候能腾出一个名额。先调过 count，过期的已经清掉。
    std::int64_t next_expiry(std::int64_t now_ns) const {
        return (sent_.empty() ? now_ns : sent_.front()) + length_ns_;
    }
    std::int64_t length_ns() const { return length_ns_; }

private:
    std::int64_t length_ns_;
    // 不用 deque：它边走边分配新块。窗口里最多几百张单，从头上删也就是挪几百个数
    std::vector<std::int64_t> sent_;
};

Verdict check(const Limits& limits, const Context& ctx, const core::OrderRequest& order);

// 这张单最坏情况下（连同同方向的在途单一起成交）会不会让仓位的绝对值变大或者反向。
bool is_reducing(const Context& ctx, const core::OrderRequest& order);

const char* to_string(Verdict v);

} // namespace quant::risk

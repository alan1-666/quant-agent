#include "quant/risk/risk.hpp"

#include <cstdlib>

namespace quant::risk {

using namespace core;

namespace {
// 最坏情况下的仓位：这张单和同方向的在途单全部成交。
std::int64_t projected(const Context& c, const OrderRequest& o) {
    return o.side == Side::Buy ? c.position + c.open_buy_qty + o.qty
                               : c.position - c.open_sell_qty - o.qty;
}
} // namespace

bool is_reducing(const Context& c, const OrderRequest& o) {
    std::int64_t after = projected(c, o);
    return o.side == Side::Buy ? (c.position < 0 && after <= 0) : (c.position > 0 && after >= 0);
}

Verdict check(const Limits& lim, const Context& c, const OrderRequest& o) {
    const Instrument& info = *c.instrument;
    bool reducing = is_reducing(c, o);

    // 1. 状态
    if (c.state == CircuitState::Halted || c.state == CircuitState::Unavailable)
        return Verdict::Halted;
    if (c.state != CircuitState::Active && !reducing)
        return Verdict::ReduceOnly;

    // 2. 白名单
    auto it = lim.instruments.find(o.instrument_id);
    if (it == lim.instruments.end())
        return Verdict::NotWhitelisted;
    const InstrumentLimits& il = it->second;

    // 3. 行情
    if (c.mark_price <= 0)
        return Verdict::NoMarketData;
    if ((c.stale || c.now_ns - c.market_ts_ns > lim.stale_after_ns) && !reducing)
        return Verdict::StaleMarketData;

    // 4. 单笔大小。减仓单也要查：防的是一张错单把整个盘口打穿。
    if (o.qty > il.max_order_qty ||
        notional(o.price, info.price_exp, o.qty, info.qty_exp) > il.max_order_notional)
        return Verdict::OrderTooLarge;

    // 5. 价格带：|限价 − 标记价| ÷ 标记价 <= band，写成乘法避免除法
    if (static_cast<__int128>(std::llabs(o.price - c.mark_price)) * kMoneyOne >
        static_cast<__int128>(c.mark_price) * lim.price_band)
        return Verdict::PriceOutOfBand;

    // 6. 仓位和杠杆上限。减仓单不查：任何时候都要能把仓位减下来。
    if (!reducing) {
        Money after =
            notional(c.mark_price, info.price_exp, std::llabs(projected(c, o)), info.qty_exp);
        if (after > il.max_position_notional)
            return Verdict::InstrumentLimit;
        Money strategy = c.strategy_gross_other + after;
        if (strategy > lim.strategy_max_gross)
            return Verdict::StrategyLimit;
        Money account = c.account_gross_other + after;
        if (account > lim.account_max_gross)
            return Verdict::AccountLimit;
        // 敞口 ÷ 权益 <= 杠杆上限。权益不是正数时任何加仓都超限。
        if (c.equity <= 0 || static_cast<__int128>(account) * 10'000 >
                                 static_cast<__int128>(c.equity) * lim.max_leverage_bp)
            return Verdict::LeverageLimit;
    }

    // 7. 频率
    if (c.strategy_orders_in_window >= lim.strategy_orders_per_window)
        return Verdict::StrategyRate;
    if (c.venue_orders_in_window >= lim.venue_orders_per_window)
        return Verdict::VenueRate;
    return Verdict::Ok;
}

const char* to_string(Verdict v) {
    switch (v) {
    case Verdict::Ok:
        return "ok";
    case Verdict::Halted:
        return "halted";
    case Verdict::ReduceOnly:
        return "reduce_only";
    case Verdict::NotWhitelisted:
        return "not_whitelisted";
    case Verdict::NoMarketData:
        return "no_market_data";
    case Verdict::StaleMarketData:
        return "stale_market_data";
    case Verdict::OrderTooLarge:
        return "order_too_large";
    case Verdict::PriceOutOfBand:
        return "price_out_of_band";
    case Verdict::InstrumentLimit:
        return "instrument_limit";
    case Verdict::StrategyLimit:
        return "strategy_limit";
    case Verdict::AccountLimit:
        return "account_limit";
    case Verdict::LeverageLimit:
        return "leverage_limit";
    case Verdict::StrategyRate:
        return "strategy_rate";
    case Verdict::VenueRate:
        return "venue_rate";
    }
    return "?";
}

} // namespace quant::risk

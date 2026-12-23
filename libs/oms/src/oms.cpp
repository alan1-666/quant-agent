#include "quant/oms/oms.hpp"

#include <algorithm>
#include <cstdlib>

namespace quant::oms {

using namespace core;
using risk::CircuitState;

Oms::Oms(std::span<const Instrument> instruments, Config config) : config_(std::move(config)) {
    for (const auto& i : instruments) {
        validate(i);
        Leg l;
        l.info = i;
        legs_.push_back(std::move(l));
    }
}

Oms::Leg* Oms::leg(std::uint32_t id) {
    auto it =
        std::find_if(legs_.begin(), legs_.end(), [&](const Leg& l) { return l.info.id == id; });
    return it == legs_.end() ? nullptr : &*it;
}
const Oms::Leg* Oms::leg(std::uint32_t id) const {
    return const_cast<Oms*>(this)->leg(id);
}

std::int64_t Oms::position(std::uint32_t id) const {
    const Leg* l = leg(id);
    return l ? l->position : 0;
}

std::optional<State> Oms::live_order_state(std::uint32_t id) const {
    const Leg* l = leg(id);
    return l && l->live ? std::optional(l->live->state) : std::nullopt;
}

double Oms::position_weight(std::uint32_t id) const {
    const Leg* l = leg(id);
    if (!l || l->mark <= 0 || config_.capital <= 0)
        return 0.0;
    Money value = notional(l->mark, l->info.price_exp, l->position, l->info.qty_exp);
    Money budget = mul_div_round(config_.capital, config_.leverage_bp, 10'000);
    return static_cast<double>(value) / static_cast<double>(budget);
}

Money Oms::gross_except(const Leg& skip) const {
    Money total = 0;
    for (const auto& l : legs_)
        if (&l != &skip)
            total += notional(l.mark, l.info.price_exp, std::llabs(l.position), l.info.qty_exp);
    return total;
}

void Oms::on_market(std::uint32_t id, std::int64_t bid, std::int64_t ask, std::int64_t mark,
                    std::int64_t ts_ns) {
    if (Leg* l = leg(id)) {
        l->bid = bid;
        l->ask = ask;
        l->mark = mark;
        l->market_ts_ns = ts_ns;
    }
}

void Oms::on_target(std::uint32_t id, double weight, std::int64_t now_ns,
                    std::vector<Command>& out) {
    Leg* l = leg(id);
    auto w = from_double(weight, kMoneyExp);
    if (!l || !w || l->bid <= 0 || l->ask <= 0)
        return; // 没有行情就没法换算数量，等下一次目标
    // 目标数量 = weight × 资金 × 杠杆 ÷ 参考价，往 0 的方向取整到 lot
    Money budget = mul_div_round(config_.capital, config_.leverage_bp, 10'000);
    Money target_value = mul_div_round(budget, *w, kMoneyOne);
    std::int64_t ref = (l->bid + l->ask) / 2;
    if (l->info.kind == Kind::Spot) {
        // 现货不能借钱：亏过钱以后，目标不能超过手里的权益。留出保护价的余量，
        // 这样哪怕真按保护价成交也付得起。
        Money funds = mul_div_round(equity_, kMoneyOne, kMoneyOne + config_.cross_band);
        target_value = std::min(target_value, mul_div_round(funds, *w, kMoneyOne));
        ref = l->ask;
    }
    std::int64_t unit =
        ref * pow10(kMoneyExp - l->info.price_exp - l->info.qty_exp); // 一个最小数量单位值多少钱
    std::int64_t qty = trunc_to_step(target_value / unit, l->info.lot);
    if (state_ == CircuitState::Flatten)
        qty = 0;
    if (!l->has_target || qty != l->target_qty) {
        l->target_qty = qty;
        l->has_target = true;
        l->executing = false; // 新目标，执行的截止时间重新算
        l->next_try_ns = 0;
    }
    pump(*l, now_ns, out);
}

void Oms::cancel(Leg& l, std::int64_t now_ns, std::vector<Command>& out) {
    if (!l.live || !next(l.live->state, Event::CancelRequested))
        return;
    l.live->state = *next(l.live->state, Event::CancelRequested);
    l.live->last_event_ns = now_ns;
    out.push_back({Command::Kind::Cancel, l.live->order});
}

void Oms::pump(Leg& l, std::int64_t now_ns, std::vector<Command>& out) {
    std::int64_t delta = l.target_qty - l.position;

    if (l.live) {
        const Live& o = *l.live;
        if (o.state != State::New && o.state != State::PartiallyFilled)
            return; // 在等回报
        // 挂着的单还合不合适：方向和剩余数量要和现在的差额一致，没超时，状态允许
        std::int64_t remaining = o.order.qty - o.filled;
        bool wanted =
            l.has_target && (o.order.side == Side::Buy ? delta == remaining : delta == -remaining);
        bool expired = now_ns - o.placed_ns >= config_.requote_ns || now_ns >= l.deadline_ns;
        if (!wanted || expired || state_ >= CircuitState::Halted)
            cancel(l, now_ns, out);
        return;
    }

    if (!l.has_target || state_ == CircuitState::Halted || now_ns < l.next_try_ns)
        return;
    if (l.bid <= 0 || l.ask <= 0)
        return;

    std::int64_t qty = trunc_to_step(std::llabs(delta), l.info.lot);
    std::int64_t mid = (l.bid + l.ask) / 2;
    Money value = qty == 0 ? 0 : notional(mid, l.info.price_exp, qty, l.info.qty_exp);
    if (qty == 0 || value < std::max(config_.rebalance_threshold, l.info.min_notional)) {
        l.executing = false; // 已经到位（或者差得太少，不值得动）
        return;
    }
    if (!l.executing) {
        l.executing = true;
        l.deadline_ns = now_ns + config_.deadline_ns;
    }

    bool buy = delta > 0;
    // 现货是 AMM 的池子，没有挂单这回事，一律直接兑换
    bool passive = config_.algo == Algo::PassiveThenCross && l.info.kind == Kind::Perp &&
                   now_ns < l.deadline_ns && state_ != CircuitState::Flatten;
    OrderRequest order;
    order.cl_id = (static_cast<std::uint64_t>(config_.start_sec) << 32) | ++seq_;
    order.instrument_id = l.info.id;
    order.side = buy ? Side::Buy : Side::Sell;
    order.qty = qty;
    if (passive) {
        order.kind = OrderKind::PostOnly;
        order.price = buy ? l.bid : l.ask;
    } else {
        // 保护价：买单最多付 卖一 × (1 + band)，卖单最少收 买一 × (1 − band)。
        // 整个式子先精确算出来，再往带宽里面取整：买价往下、卖价往上，绝不超出带宽。
        order.kind = OrderKind::Ioc;
        __int128 exact = static_cast<__int128>(buy ? l.ask : l.bid) *
                         (kMoneyOne + (buy ? config_.cross_band : -config_.cross_band));
        std::int64_t whole =
            static_cast<std::int64_t>(exact / kMoneyOne); // 价格是正数，这里是向下取整
        bool has_fraction = exact % kMoneyOne != 0;
        order.price = buy ? floor_to_step(whole, l.info.tick)
                          : ceil_to_step(whole + (has_fraction ? 1 : 0), l.info.tick);
    }

    // 超过单笔上限就按上限切小，剩下的等这一笔结束后接着下。
    // 上限的本意是让大单分几笔走，不是让它永远发不出去。
    if (auto it = config_.limits.instruments.find(l.info.id);
        it != config_.limits.instruments.end()) {
        // 一个最小数量单位在这个价格上值多少钱
        std::int64_t unit = order.price * pow10(kMoneyExp - l.info.price_exp - l.info.qty_exp);
        std::int64_t cap = std::min(it->second.max_order_qty, it->second.max_order_notional / unit);
        order.qty = std::min(order.qty, trunc_to_step(cap, l.info.lot));
    }

    while (!recent_orders_.empty() && now_ns - recent_orders_.front() >= config_.rate_window_ns)
        recent_orders_.pop_front();
    risk::Context ctx;
    ctx.instrument = &l.info;
    ctx.now_ns = now_ns;
    ctx.state = state_;
    ctx.mark_price = l.mark;
    ctx.market_ts_ns = l.market_ts_ns;
    ctx.position = l.position;
    ctx.strategy_gross_other = ctx.account_gross_other = gross_except(l);
    ctx.equity = equity_;
    ctx.strategy_orders_in_window = ctx.venue_orders_in_window =
        static_cast<int>(recent_orders_.size());
    // 上限小到连一个最小下单量都放不下：按「单笔超限」拒绝，不能发出数量为 0 的单
    auto verdict =
        order.qty > 0 ? risk::check(config_.limits, ctx, order) : risk::Verdict::OrderTooLarge;
    if (verdict != risk::Verdict::Ok) {
        --seq_; // 没发出去，序号不占用
        ++counters_.risk_rejects;
        counters_.last_risk_verdict = verdict;
        ++counters_.risk_rejects_by_verdict[static_cast<std::size_t>(verdict)];
        l.next_try_ns = now_ns + config_.retry_ns;
        // 连续被拒：策略切到只许减仓。已经不是 Active 时不重复计。
        // 行情断了不算：那是数据的问题，不是策略在乱下单，行情恢复后应当能接着交易。
        if (verdict != risk::Verdict::StaleMarketData && state_ == CircuitState::Active &&
            ++consecutive_rejects_ >= config_.limits.max_consecutive_rejects)
            state_ = CircuitState::ReduceOnly;
        return;
    }
    consecutive_rejects_ = 0;
    recent_orders_.push_back(now_ns);
    ++counters_.orders;
    l.live = Live{order, State::PendingNew, 0, now_ns, now_ns};
    out.push_back({Command::Kind::New, order});
}

void Oms::apply(Leg& l, Event e, std::int64_t now_ns, std::vector<Command>& out) {
    auto to = next(l.live->state, e);
    if (!to) {
        ++counters_.unexpected_reports;
        return;
    }
    l.live->state = *to;
    l.live->last_event_ns = now_ns;
    if (!is_terminal(*to))
        return;

    Live done = *l.live;
    l.live.reset();
    if (*to == State::Rejected) {
        ++counters_.venue_rejects;
        l.next_try_ns = now_ns + 1; // 至少等到下一个事件再试，避免在同一时刻反复被拒
    } else if (*to == State::Canceled && done.order.kind == OrderKind::Ioc) {
        l.next_try_ns = now_ns + config_.retry_ns; // 吃单没吃到（价格跑出保护价），过一会儿再试
    }
    pump(l, now_ns, out);
}

void Oms::on_report(const ExecReport& r, std::int64_t now_ns, std::vector<Command>& out) {
    Leg* l = leg(r.instrument_id);
    if (!l || !l->live || l->live->order.cl_id != r.cl_id) {
        // 撤一张已经结束的单会收到「没有这张单」，不算异常
        if (r.reason != RejectReason::UnknownOrder)
            ++counters_.unexpected_reports;
        return;
    }
    switch (r.status) {
    case OrderStatus::New:
        return apply(*l, Event::Ack, now_ns, out);
    case OrderStatus::Rejected:
        if (r.reason == RejectReason::UnknownOrder)
            return; // 撤单被拒：单子已经不在了，成交或撤销的回报会另外到
        return apply(*l, Event::Reject, now_ns, out);
    case OrderStatus::Canceled:
        return apply(*l, Event::CancelAck, now_ns, out);
    case OrderStatus::PartiallyFilled:
    case OrderStatus::Filled: {
        Event e = r.status == OrderStatus::Filled ? Event::Fill : Event::PartialFill;
        if (!next(l->live->state, e)) {
            ++counters_.unexpected_reports;
            return;
        }
        // 持仓跟着成交回报走
        l->position += r.side == Side::Buy ? r.fill_qty : -r.fill_qty;
        l->live->filled += r.fill_qty;
        return apply(*l, e, now_ns, out);
    }
    }
}

void Oms::on_not_found(std::uint64_t cl_id, std::int64_t now_ns, std::vector<Command>& out) {
    for (auto& l : legs_)
        if (l.live && l.live->order.cl_id == cl_id) {
            // 我们以为发出去的单交易所没有：本地状态已经不可信，切到只许减仓，等人来看
            if (l.live->state == State::Unknown)
                state_ = risk::strictest(state_, CircuitState::ReduceOnly);
            return apply(l, Event::NotFound, now_ns, out);
        }
    ++counters_.unexpected_reports;
}

void Oms::on_closed_out(std::uint32_t id) {
    if (Leg* l = leg(id))
        *l = Leg{.info = std::move(l->info), .live = std::nullopt};
}

void Oms::on_timer(std::int64_t now_ns, std::vector<Command>& out) {
    for (auto& l : legs_) {
        if (l.live && now_ns - l.live->last_event_ns >= config_.report_timeout_ns &&
            next(l.live->state, Event::Timeout)) {
            l.live->state = State::Unknown;
            l.live->last_event_ns = now_ns;
            ++counters_.timeouts;
            out.push_back({Command::Kind::Query, l.live->order});
        }
        pump(l, now_ns, out);
    }
}

void Oms::escalate(CircuitState state, std::int64_t now_ns, std::vector<Command>& out) {
    state_ = risk::strictest(state_, state);
    if (state_ < CircuitState::Halted)
        return;
    for (auto& l : legs_) {
        if (state_ == CircuitState::Flatten) {
            l.target_qty = 0;
            l.has_target = true;
            l.executing = false;
            l.next_try_ns = 0;
        }
        pump(l, now_ns, out); // 有挂单就撤；Flatten 且没有挂单就直接发平仓单
    }
}

} // namespace quant::oms

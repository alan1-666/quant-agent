#include "quant/oms/oms.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <utility>

namespace quant::oms {

using namespace core;
using risk::CircuitState;
using MdState = MdStatus::State;

namespace {
// 实盘里一个品种连着被交易所拒，多半是仓位已经被别人平掉了，再发也是被拒；而一直有单在途，
// 对账就没法比，永远发现不了。所以越被拒越慢：第几张被拒，就歇它在路上那段时间的几倍再试。
// 单子一张张排队发，品种一多，光排队就要好几秒，这样歇才总有一段时间没有单在途。
// 连着这么多张以后，固定歇这么久。它比快照的超时（AccountConfig::step_timeout_ns）长，
// 被拒时要的那份来得及在下一张之前回来。
constexpr int kVenueRejectsInARow = 10;
constexpr std::int64_t kVenueRejectPauseNs = 15'000'000'000;
} // namespace

Oms::Oms(std::span<const Instrument> instruments, Config config, risk::Circuits* circuits,
         risk::OrderWindow* venue_orders)
    : config_(std::move(config)), shared_circuits_(circuits), own_orders_(config_.rate_window_ns),
      venue_orders_(venue_orders) {
    if (config_.strategy_id > 0xffff)
        throw std::invalid_argument("策略号 " + std::to_string(config_.strategy_id) +
                                    " 超过 65535，编不进订单号");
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

std::int64_t Oms::venue_diff(std::uint32_t id) const {
    const Leg* l = leg(id);
    return l ? l->venue_diff : 0;
}

void Oms::set_venue_diff(std::uint32_t id, std::int64_t diff) {
    if (Leg* l = leg(id))
        l->venue_diff = diff;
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

void Oms::on_md_status(std::uint32_t id, MdState state) {
    if (id == 0)
        venue_md_ = state;
    else if (Leg* l = leg(id))
        l->md = state;
}

void Oms::set_gate(std::uint32_t id, Gate gate) {
    if (Leg* l = leg(id))
        l->gate = gate;
}

// 订单号，64 位：
//   策略号是 0：启动秒数 << 32 | 序号。
//   策略号非 0：(启动秒数 + 序号的高 16 位) << 32 | 策略号 << 16 | 序号的低 16 位。
// 序号用满 16 位后往秒数里进位，所以不会用完。只要平均每秒下单不到 65536 张，
// 进位后的秒数就不会超过现在，下一次重启取到的秒数一定更大，不会撞号。
std::uint64_t Oms::next_id() {
    std::uint64_t seq = ++seq_, sec = config_.start_sec;
    if (config_.strategy_id == 0)
        return sec << 32 | seq;
    return (sec + (seq >> 16)) << 32 | static_cast<std::uint64_t>(config_.strategy_id) << 16 |
           (seq & 0xffff);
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
    if (state() == CircuitState::Flatten)
        qty = 0;
    if (!l->has_target || qty != l->target_qty) {
        l->target_qty = qty;
        l->has_target = true;
        l->paused = false;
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
    // 吃单只有在已经不想要它的时候才撤，之后的单算新的一次执行，见 apply
    if (live() && l.live->order.kind == OrderKind::Ioc)
        l.executing = false;
    out.push_back({Command::Kind::Cancel, l.live->order});
}

void Oms::pump(Leg& l, std::int64_t now_ns, std::vector<Command>& out) {
    const CircuitState circuit = state();
    // 场所或品种不可用：什么都不发。挂着的单留在交易所，恢复之后再处理。
    if (circuit == CircuitState::Unavailable || md_state(l) == MdState::Unavailable)
        return;
    if (circuit != CircuitState::Flatten) {
        l.flattening = false;
    } else if (!l.flattening || l.target_qty != 0) {
        l.flattening = true;
        l.target_qty = 0;
        l.has_target = true;
        l.executing = false;
        l.next_try_ns = 0;
    }

    const std::int64_t held = l.position + l.venue_diff; // 交易所那边真正有多少
    std::int64_t goal = l.target_qty;
    bool stale = md_state(l) == MdState::Stale;
    bool reduce_only = circuit == CircuitState::ReduceOnly || stale ||
                       now_ns - l.market_ts_ns > config_.limits.stale_after_ns;
    if ((config_.clamp_to_reduce && reduce_only) || l.gate == Gate::ReduceOnly)
        goal = std::clamp(goal, std::min<std::int64_t>(held, 0), std::max<std::int64_t>(held, 0));
    if (l.gate == Gate::Closed && circuit != CircuitState::Flatten)
        goal = held;
    std::int64_t delta = goal - held;

    if (l.live) {
        const Live& o = *l.live;
        if (o.state != State::New && o.state != State::PartiallyFilled)
            return; // 在等回报
        // 挂着的单还合不合适：方向和剩余数量要和现在的差额一致，没超时，状态允许。
        // 按单笔上限切小过的单，剩余数量本来就比差额少，不能因此撤掉
        std::int64_t remaining = o.order.qty - o.filled;
        std::int64_t need = trunc_to_step(std::llabs(delta), l.info.lot);
        bool wanted = l.has_target && (o.order.side == Side::Buy) == (delta > 0) &&
                      (o.sliced ? remaining <= need : remaining == need);
        // 挂单才有「挂太久」和「平仓时改成吃单」。吃单本来就是最急的那一种，撤掉只会更慢：
        // 链上的单从收到到成交要好几秒，先授权再兑换时更久。一直没有结果的，on_timer 会去查
        bool rests = o.order.kind != OrderKind::Ioc;
        bool expired = (rests || !live()) &&
                       (now_ns - o.placed_ns >= config_.requote_ns || now_ns >= l.deadline_ns);
        bool halted =
            circuit == CircuitState::Halted || (rests && circuit == CircuitState::Flatten);
        if (!wanted || expired || halted)
            cancel(l, now_ns, out);
        return;
    }

    if (!l.has_target || circuit == CircuitState::Halted || now_ns < l.next_try_ns ||
        (l.paused && circuit != CircuitState::Flatten))
        return;
    if (l.bid <= 0 || l.ask <= 0)
        return;

    std::int64_t qty = trunc_to_step(std::llabs(delta), l.info.lot);
    std::int64_t mid = (l.bid + l.ask) / 2;
    Money value = qty == 0 ? 0 : notional(mid, l.info.price_exp, qty, l.info.qty_exp);
    // 熔断平仓不看再平衡阈值：能平的都平掉。小于最小名义的交易所不收，只能留着
    Money least = circuit == CircuitState::Flatten
                      ? l.info.min_notional
                      : std::max(config_.rebalance_threshold, l.info.min_notional);
    if (qty == 0 || value < least) {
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
                   now_ns < l.deadline_ns && circuit != CircuitState::Flatten;
    OrderRequest order;
    order.cl_id = next_id();
    order.instrument_id = l.info.id;
    order.side = buy ? Side::Buy : Side::Sell;
    order.qty = qty;
    // 只切小、不放大，所以按切之前的数量判断就够了。现货不能做空，平时不用这个标记，
    // 只在熔断平仓时带上：池子的冲击上限看到它就不拦
    order.reduce_only =
        (l.info.kind == Kind::Perp || (live() && circuit == CircuitState::Flatten)) &&
        (held > 0) != buy && qty <= std::llabs(held);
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

    risk::Context ctx;
    ctx.instrument = &l.info;
    ctx.now_ns = now_ns;
    ctx.state = circuit;
    ctx.mark_price = l.mark;
    ctx.market_ts_ns = l.market_ts_ns;
    ctx.stale = stale;
    ctx.position = held;
    ctx.strategy_gross_other = ctx.account_gross_other = gross_except(l);
    ctx.equity = equity_;
    ctx.strategy_orders_in_window = own_orders_.count(now_ns);
    ctx.venue_orders_in_window =
        venue_orders_ ? venue_orders_->count(now_ns) : ctx.strategy_orders_in_window;
    // 几个账户共用场所的频率时，别人把名额占满不能挡住平仓。发出去照样计数，让别人等；
    // 自己的策略级频率仍然管着，不会失控。
    if (venue_orders_ && circuit == CircuitState::Flatten)
        ctx.venue_orders_in_window = 0;
    // 上限小到连一个最小下单量都放不下：按「单笔超限」拒绝，不能发出数量为 0 的单
    auto verdict =
        order.qty > 0 ? risk::check(config_.limits, ctx, order) : risk::Verdict::OrderTooLarge;
    if (verdict != risk::Verdict::Ok) {
        --seq_; // 没发出去，序号不占用
        ++counters_.risk_rejects;
        counters_.last_risk_verdict = verdict;
        ++counters_.risk_rejects_by_verdict[static_cast<std::size_t>(verdict)];
        l.next_try_ns = now_ns + config_.retry_ns;
        // 频率超了只是要等，有名额就再试，不等 retry_ns。只在共用场所频率时这样（实盘）：
        // 回测保持原来的等法，结果不变。
        bool crowded = venue_orders_ && verdict == risk::Verdict::VenueRate;
        if (crowded)
            l.next_try_ns = venue_orders_->next_expiry(now_ns);
        else if (venue_orders_ && verdict == risk::Verdict::StrategyRate)
            l.next_try_ns = own_orders_.next_expiry(now_ns);
        // 一个品种连续被拒：先停这一个，等目标变了再试，不连累别的品种（几十个币的策略里，
        // 总会有一个因为价格太低、名义太小之类的原因下不了单）。
        // 全部品种都停了，才说明是策略有问题，切到只许减仓。已经不是 Active 时不重复计。
        // 行情断了不算：那是数据的问题，不是策略在乱下单，行情恢复后应当能接着交易。
        // 共用的场所频率被占满也不算：多半是别的账户占的。
        if (verdict != risk::Verdict::StaleMarketData && !crowded &&
            circuit == CircuitState::Active &&
            ++l.rejects >= config_.limits.max_consecutive_rejects) {
            // 计数清零：恢复之后重新数满才会再停
            const int count = std::exchange(l.rejects, 0);
            l.paused = true;
            ++counters_.pauses;
            if (std::ranges::all_of(legs_, &Leg::paused)) {
                for (auto& each : legs_)
                    each.paused = false; // 往下由熔断状态管，减仓还要能做
                circuits().escalate(config_.strategy_id,
                                    {risk::Scope::Strategy, CircuitState::ReduceOnly,
                                     risk::Reason::RiskRejects, count,
                                     config_.limits.max_consecutive_rejects},
                                    now_ns);
            }
        }
        return;
    }
    l.rejects = 0;
    own_orders_.add(now_ns);
    if (venue_orders_)
        venue_orders_->add(now_ns);
    ++counters_.orders;
    l.live = Live{
        .order = order, .sliced = order.qty < qty, .placed_ns = now_ns, .last_event_ns = now_ns};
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
    if (e != Event::Reject)
        l.venue_rejects = 0;
    if (!is_terminal(*to))
        return;

    Live done = *l.live;
    l.live.reset();
    if (*to == State::Rejected) {
        ++counters_.venue_rejects;
        // 至少等到下一个事件再试，避免在同一时刻反复被拒
        std::int64_t pause = 1;
        if (live())
            pause = l.venue_rejects >= kVenueRejectsInARow
                        ? kVenueRejectPauseNs
                        : std::clamp(l.venue_rejects * (now_ns - done.placed_ns), pause,
                                     kVenueRejectPauseNs);
        l.next_try_ns = now_ns + pause;
    } else if (*to == State::Canceled && done.order.kind == OrderKind::Ioc &&
               (l.executing || !live())) {
        // 吃单没吃到（价格跑出保护价），过一会儿再试。executing 是假的，说明它结束之前主意就变了
        // （新目标、开始平仓、我们自己撤的）：接下来的单和它无关，马上发
        l.next_try_ns = now_ns + config_.retry_ns;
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
        if (r.reason != RejectReason::WouldCross) // 这是盘口动得快，不算
            ++l->venue_rejects;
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
            // 我们以为发出去的单交易所没有：这家场所的状态已经不可信，整个场所切到只许减仓，等人来看
            if (l.live->state == State::Unknown)
                circuits().escalate(static_cast<std::uint32_t>(config_.venue),
                                    {.scope = risk::Scope::Venue,
                                     .state = CircuitState::ReduceOnly,
                                     .reason = risk::Reason::OrderNotFound,
                                     .instrument_id = l.info.id},
                                    now_ns);
            return apply(l, Event::NotFound, now_ns, out);
        }
    ++counters_.unexpected_reports;
}

void Oms::on_closed_out(std::uint32_t id) {
    if (Leg* l = leg(id))
        *l = Leg{.info = std::move(l->info), .live = std::nullopt};
}

void Oms::adopt(std::uint32_t id, std::int64_t position) {
    Leg* l = leg(id);
    if (!l)
        throw std::invalid_argument("要接管的持仓不在品种表里：" + std::to_string(id));
    l->position = position;
    l->venue_diff = 0;
    l->live.reset();
    l->target_qty = 0;
    l->has_target = l->executing = false;
    l->next_try_ns = 0;
    l->venue_rejects = 0;
}

void Oms::on_timer(std::int64_t now_ns, std::vector<Command>& out) {
    bool venue_down = state() == CircuitState::Unavailable;
    for (auto& l : legs_) {
        if (venue_down || md_state(l) == MdState::Unavailable) {
            // 查单也没有意义。查不到的时间从恢复之后重新算，免得一次断线就留下要人工恢复的熔断
            if (l.live && l.live->state == State::Unknown)
                l.live->unknown_ns = now_ns;
            continue;
        }
        if (l.live && now_ns - l.live->last_event_ns >= config_.report_timeout_ns) {
            // 挂单收到以后就一直在场上，没有下一条回报可等。吃单不会留在场上，收到以后也必须有结果。
            // 回测不查：成交模型要等下一根 K 线才撮合
            const bool resting =
                (l.live->state == State::New || l.live->state == State::PartiallyFilled) &&
                (l.live->order.kind != OrderKind::Ioc || !live());
            bool first = !resting && next(l.live->state, Event::Timeout).has_value();
            if (first) {
                l.live->state = State::Unknown;
                l.live->unknown_ns = now_ns;
                ++counters_.timeouts;
            }
            // 查单的回答也可能丢，所以还没查到就隔一个超时再查一次
            if (first || l.live->state == State::Unknown) {
                l.live->last_event_ns = now_ns;
                out.push_back({Command::Kind::Query, l.live->order});
            }
        }
        pump(l, now_ns, out);
    }
}

Oms::Unknown Oms::oldest_unknown(std::int64_t now_ns) const {
    Unknown u;
    for (const auto& l : legs_)
        if (l.live && l.live->state == State::Unknown && now_ns - l.live->unknown_ns >= u.age_ns)
            u = {l.info.id, now_ns - l.live->unknown_ns};
    return u;
}

void Oms::escalate(CircuitState state, std::int64_t now_ns, std::vector<Command>& out) {
    circuits().escalate(
        config_.strategy_id,
        {.scope = risk::Scope::Strategy, .state = state, .reason = risk::Reason::Manual}, now_ns);
    if (this->state() >= CircuitState::Halted)
        for (auto& l : legs_)
            pump(l, now_ns, out); // 有挂单就撤；Flatten 且没有挂单就直接发平仓单
}

} // namespace quant::oms

#include "quant/sim/sim.hpp"

#include "quant/sim/univ3.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string>

namespace quant::sim {

using namespace core;

namespace {
constexpr std::int64_t kMinuteNs = 60'000'000'000;
constexpr std::int64_t kMultOne = 10'000;

ExecReport report(const OrderRequest& o, std::int64_t ts, OrderStatus status,
                  RejectReason reason = RejectReason::None) {
    ExecReport r;
    r.ts_ns = ts;
    r.cl_id = o.cl_id;
    r.instrument_id = o.instrument_id;
    r.status = status;
    r.reason = reason;
    r.side = o.side;
    return r;
}
} // namespace

Sim::Sim(std::span<const Instrument> instruments, Config config)
    : config_(config), cash_(config.initial_cash) {
    for (const auto& i : instruments) {
        validate(i);
        // ponytail: 只有一个现金账户。永续的现金记账可以是负数，现货的现金是真要付出去的，
        // 两种放一起，现金就说不清了。要做期现组合时，改成每个场所一个账户。
        if (i.kind != instruments.front().kind)
            throw std::invalid_argument("现货和永续不能放在同一个回测里：" + i.symbol);
        books_.push_back({.info = i});
    }
}

Sim::Book* Sim::book(std::uint32_t id) {
    auto it =
        std::find_if(books_.begin(), books_.end(), [&](const Book& b) { return b.info.id == id; });
    return it == books_.end() ? nullptr : &*it;
}
const Sim::Book* Sim::book(std::uint32_t id) const {
    return const_cast<Sim*>(this)->book(id);
}

Bbo Sim::bbo(std::uint32_t id) const {
    const Book* b = book(id);
    if (b && b->quote.ask > 0)
        return b->quote;
    if (!b || b->last_close == 0)
        return {};
    std::int64_t half = b->info.half_spread_ticks * b->info.tick;
    return {b->last_close - half, b->last_close + half};
}

std::int64_t Sim::position(std::uint32_t id) const {
    const Book* b = book(id);
    return b ? b->position : 0;
}

Money Sim::equity() const {
    Money total = cash_;
    for (const auto& b : books_)
        total += notional(b.last_close, b.info.price_exp, b.position, b.info.qty_exp);
    return total;
}

void Sim::submit(const OrderRequest& o, std::int64_t now_ns, std::vector<ExecReport>& out) {
    auto reject = [&](RejectReason why) {
        out.push_back(report(o, now_ns, OrderStatus::Rejected, why));
    };
    Book* b = book(o.instrument_id);
    if (!b)
        return reject(RejectReason::UnknownInstrument);
    if (std::any_of(orders_.begin(), orders_.end(),
                    [&](const Resting& r) { return r.order.cl_id == o.cl_id; }))
        return reject(RejectReason::DuplicateId);
    if (o.price <= 0 || o.price % b->info.tick != 0)
        return reject(RejectReason::BadPrice);
    if (o.qty <= 0 || o.qty % b->info.lot != 0)
        return reject(RejectReason::BadQty);
    if (notional(o.price, b->info.price_exp, o.qty, b->info.qty_exp) < b->info.min_notional)
        return reject(RejectReason::BelowMinNotional);
    if (b->info.kind == Kind::Spot) {
        if (o.kind != OrderKind::Ioc)
            return reject(RejectReason::PoolHasNoBook);
        // 买入按保护价算也要付得起，等于链上授权的最多付出
        if (o.side == Side::Buy
                ? notional(o.price, b->info.price_exp, o.qty, b->info.qty_exp) > cash_
                : o.qty > b->position)
            return reject(RejectReason::InsufficientFunds);
        // 池子的状态没人交易就不变，所以现在算出的冲击就是成交时的冲击。熔断平仓的单不受上限管，
        // 和真网关一样，只靠保护价兜底
        auto q = pool_quote(*b, o);
        if (!q || (q->too_far && !(o.reduce_only && o.side == Side::Sell))) {
            ++impact_rejects_;
            return reject(RejectReason::ImpactTooLarge);
        }
    }
    if (o.kind == OrderKind::PostOnly && (b->last_close != 0 || b->quote.ask > 0)) {
        Bbo q = bbo(o.instrument_id);
        if (o.side == Side::Buy ? o.price >= q.ask : o.price <= q.bid)
            return reject(RejectReason::WouldCross);
    }
    orders_.push_back({o, now_ns});
    out.push_back(report(o, now_ns, OrderStatus::New));
}

void Sim::cancel(std::uint64_t cl_id, std::int64_t now_ns, std::vector<ExecReport>& out) {
    auto it = std::find_if(orders_.begin(), orders_.end(),
                           [&](const Resting& r) { return r.order.cl_id == cl_id; });
    if (it == orders_.end()) {
        OrderRequest unknown;
        unknown.cl_id = cl_id;
        out.push_back(report(unknown, now_ns, OrderStatus::Rejected, RejectReason::UnknownOrder));
        return;
    }
    out.push_back(report(it->order, now_ns, OrderStatus::Canceled));
    orders_.erase(it);
}

void Sim::fill(Book& b, const OrderRequest& o, std::int64_t price, bool maker, std::int64_t ts,
               std::vector<ExecReport>& out) {
    Money value = notional(price, b.info.price_exp, o.qty, b.info.qty_exp);
    std::int64_t rate =
        mul_div_round(maker ? b.info.maker_fee : b.info.taker_fee, config_.fee_mult_bp, kMultOne);
    Money fee = mul_div_round(value, rate, kMoneyOne);
    bool buy = o.side == Side::Buy;
    b.position += buy ? o.qty : -o.qty;
    cash_ += (buy ? -value : value) - fee;
    fees_ += fee;

    ExecReport r = report(o, ts, OrderStatus::Filled);
    r.is_maker = maker;
    r.fill_price = price;
    r.fill_qty = o.qty;
    r.fee = fee;
    out.push_back(r);
}

std::optional<Sim::PoolSwap> Sim::pool_quote(const Book& b, const OrderRequest& o) const {
    using univ3::Int;
    const Instrument& i = b.info;
    auto ten = [](int e) { return Int(pow10(e)); };
    // 流动性除以滑点倍数：同样的数量，价格被推得相应更远
    Int liquidity = Int(b.last_liquidity) * kMultOne / config_.slip_mult_bp;
    if (b.last_close <= 0 || liquidity == 0)
        return std::nullopt;
    // 人看的价格 → 合约的 √价格：√(价格 × 10^(计价币小数位 − 基础币小数位)) × 2^96
    Int price = sqrt(Int((Int(b.last_close) << 192) /
                         ten(i.price_exp + i.pool.base_decimals - i.pool.quote_decimals)));
    Int amount = Int(o.qty) * ten(i.pool.base_decimals - i.qty_exp);
    auto fee = static_cast<std::uint32_t>(i.taker_fee / 100);
    bool buy = o.side == Side::Buy;
    univ3::Swap s;
    try {
        s = buy ? univ3::exact_out(price, liquidity, amount, false, fee)
                : univ3::exact_in(price, liquidity, amount, true, fee);
    } catch (const std::domain_error&) {
        return std::nullopt;
    }
    Int before = price * price, after = s.price_after * s.price_after;
    Int moved = before < after ? Int(after - before) : Int(before - after);

    PoolSwap r;
    r.too_far = moved * kMoneyOne > before * i.pool.max_impact;
    // 现金精确到链上的最小单位。均价只用来展示和记成交，除不尽时往不利的方向取整；
    // 均价不含手续费：买入除掉手续费，卖出按扣掉手续费之后真正换出去的数量算。
    Int usd = (buy ? s.in : s.out) * ten(kMoneyExp - i.pool.quote_decimals);
    Int unit = Int(o.qty) * ten(kMoneyExp - i.price_exp - i.qty_exp);
    constexpr std::uint32_t kPpm = 1'000'000;
    Int num = buy ? Int(usd * (kPpm - fee)) : Int(usd * kPpm);
    Int den = buy ? Int(unit * kPpm) : Int(unit * (kPpm - fee));
    r.price = static_cast<std::int64_t>(Int(buy ? Int((num + den - 1) / den) : Int(num / den)));
    r.cash = static_cast<std::int64_t>(usd) * (buy ? -1 : 1);
    return r;
}

void Sim::swap(Book& b, const OrderRequest& o, const Bar& bar, std::vector<ExecReport>& out) {
    using univ3::Int;
    const Instrument& i = b.info;
    bool buy = o.side == Side::Buy;
    // gas 用基础币（ETH）付，按这一分钟的开盘价折成美元，向上取整
    Int scale = pow10(i.pool.base_decimals);
    Int wei = Int(i.pool.gas_units) * bar.gas_price_wei;
    Money gas = static_cast<std::int64_t>(
        Int((wei * bar.open * pow10(kMoneyExp - i.price_exp) + scale - 1) / scale));
    gas = mul_div_round(gas, config_.fee_mult_bp, kMultOne);
    cash_ -= gas;
    fees_ += gas;
    gas_ += gas;

    Money limit = notional(o.price, i.price_exp, o.qty, i.qty_exp);
    auto q = pool_quote(b, o);
    if (!q ||
        (buy ? bar.high > o.price || -q->cash > limit : bar.low < o.price || q->cash < limit)) {
        ++reverts_;
        ExecReport r = report(o, bar.open_time_ns, OrderStatus::Canceled);
        r.fee = gas;
        out.push_back(r);
        return;
    }
    // 均价乘数量和现金的差就是手续费（含均价取整的零头），所以现金一定和链上算的一致
    Money value = notional(q->price, i.price_exp, o.qty, i.qty_exp);
    Money pool_fee = buy ? -q->cash - value : value - q->cash;
    Money extra = mul_div_round(pool_fee, config_.fee_mult_bp - kMultOne, kMultOne);
    cash_ += q->cash - extra;
    fees_ += pool_fee + extra;
    b.position += buy ? o.qty : -o.qty;

    ExecReport r = report(o, bar.open_time_ns, OrderStatus::Filled);
    r.fill_price = q->price;
    r.fill_qty = o.qty;
    r.fee = pool_fee + extra + gas;
    out.push_back(r);
}

std::int64_t Sim::slipped(const Book& b, std::int64_t price, bool buy) const {
    // 先精确算出 价格 × (1 ± 滑点)，再往不利方向取整到 tick。
    // 买价只会往上取、卖价只会往下取，不会因为舍入少算滑点。
    std::int64_t rate = mul_div_round(b.info.slippage, config_.slip_mult_bp, kMultOne);
    __int128 exact = static_cast<__int128>(price) * (kMoneyOne + (buy ? rate : -rate));
    std::int64_t whole = static_cast<std::int64_t>(exact / kMoneyOne); // 向下取整
    bool has_fraction = exact % kMoneyOne != 0;
    return buy ? ceil_to_step(whole + (has_fraction ? 1 : 0), b.info.tick)
               : floor_to_step(whole, b.info.tick);
}

void Sim::close_out(std::uint32_t id, std::int64_t now_ns, std::vector<ExecReport>& out) {
    Book* b = book(id);
    if (!b)
        return;
    if (b->info.kind == Kind::Spot)
        throw std::logic_error("池子没有下线结算");
    std::erase_if(orders_, [&](const Resting& r) { return r.order.instrument_id == id; });
    if (b->position == 0)
        return;
    OrderRequest o;
    o.instrument_id = id;
    o.side = b->position > 0 ? Side::Sell : Side::Buy;
    o.qty = std::llabs(b->position);
    fill(*b, o, slipped(*b, b->last_close, o.side == Side::Buy), false, now_ns, out);
}

void Sim::on_bar(std::uint32_t id, const Bar& bar, std::vector<ExecReport>& out) {
    Book* b = book(id);
    if (!b)
        return;

    for (auto it = orders_.begin(); it != orders_.end();) {
        const OrderRequest& o = it->order;
        // 不看未来：这根 K 线必须在订单提交之后才开始。
        if (o.instrument_id != id || it->submit_ns > bar.open_time_ns) {
            ++it;
            continue;
        }
        bool buy = o.side == Side::Buy;
        if (b->info.kind == Kind::Spot) {
            swap(*b, o, bar, out);
            it = orders_.erase(it);
        } else if (o.kind == OrderKind::Ioc) {
            std::int64_t price = slipped(*b, bar.open, buy);
            if (buy ? price <= o.price : price >= o.price)
                fill(*b, o, price, false, bar.open_time_ns, out);
            else
                out.push_back(report(o, bar.open_time_ns, OrderStatus::Canceled));
            it = orders_.erase(it);
        } else if (buy ? bar.low < o.price : bar.high > o.price) {
            fill(*b, o, o.price, true, bar.open_time_ns + kMinuteNs, out);
            it = orders_.erase(it);
        } else {
            ++it;
        }
    }
    b->last_close = bar.close;
    b->last_liquidity = bar.liquidity;
}

void Sim::on_quote(std::uint32_t id, Bbo q, std::int64_t now, std::vector<ExecReport>& out) {
    Book* b = book(id);
    if (!b || q.bid <= 0 || q.ask <= 0)
        return;
    b->quote = q;
    bool spot = b->info.kind == Kind::Spot;
    if (spot)
        b->last_close = q.bid + (q.ask - q.bid) / 2; // 池内价格
    for (auto it = orders_.begin(); it != orders_.end();) {
        const OrderRequest o = it->order;
        if (o.instrument_id != id) {
            ++it;
            continue;
        }
        bool buy = o.side == Side::Buy;
        if (spot) {
            std::int64_t p = b->last_close;
            swap(*b, o, {now, p, p, p, p, b->last_liquidity, b->last_gas}, out);
        } else if (o.kind == OrderKind::Ioc) {
            std::int64_t price = slipped(*b, buy ? q.ask : q.bid, buy);
            if (buy ? price <= o.price : price >= o.price)
                fill(*b, o, price, false, now, out);
            else
                out.push_back(report(o, now, OrderStatus::Canceled));
        } else if (buy ? q.ask < o.price : q.bid > o.price) {
            fill(*b, o, o.price, true, now, out);
        } else {
            ++it;
            continue;
        }
        it = orders_.erase(it);
    }
}

void Sim::set_mark(std::uint32_t id, std::int64_t mark) {
    if (Book* b = book(id))
        b->last_close = mark;
}

std::int64_t Sim::mark(std::uint32_t id) const {
    const Book* b = book(id);
    return b ? b->last_close : 0;
}

void Sim::set_pool(std::uint32_t id, double liquidity, std::int64_t gas_price_wei) {
    if (Book* b = book(id)) {
        b->last_liquidity = liquidity;
        b->last_gas = gas_price_wei;
    }
}

void Sim::restore(Money cash, Money fees, Money funding, std::span<const Holding> holdings) {
    for (const auto& h : holdings)
        if (!book(h.instrument_id))
            throw std::invalid_argument("存盘里的持仓不在品种表里：" +
                                        std::to_string(h.instrument_id));
    cash_ = cash;
    fees_ = fees;
    funding_ = funding;
    for (const auto& h : holdings) {
        Book* b = book(h.instrument_id);
        b->position = h.position;
        b->last_close = h.mark;
    }
}

Money Sim::on_funding(std::uint32_t id, std::int64_t rate, std::int64_t mark_price) {
    return on_funding(id, rate, mark_price, position(id));
}

Money Sim::on_funding(std::uint32_t id, std::int64_t rate, std::int64_t mark_price,
                      std::int64_t position) {
    const Book* b = book(id);
    if (!b || position == 0)
        return 0;
    // 持仓价值带符号：多头为正。费率为正时多头付钱。
    Money value = notional(mark_price, b->info.price_exp, position, b->info.qty_exp);
    Money paid = mul_div_round(value, rate, kMoneyOne);
    cash_ -= paid;
    funding_ += paid;
    return paid;
}

} // namespace quant::sim

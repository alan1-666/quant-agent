#include "quant/sim/sim.hpp"

#include <algorithm>
#include <stdexcept>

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
        if (i.kind != Kind::Perp)
            throw std::invalid_argument(i.symbol + "：现货的成交模型还没有（L1.6）");
        books_.push_back({i, 0, 0});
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
    if (o.kind == OrderKind::PostOnly && b->last_close != 0) {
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

void Sim::on_bar(std::uint32_t id, const Bar& bar, std::vector<ExecReport>& out) {
    Book* b = book(id);
    if (!b)
        return;
    std::int64_t slip_rate = mul_div_round(b->info.slippage, config_.slip_mult_bp, kMultOne);

    for (auto it = orders_.begin(); it != orders_.end();) {
        const OrderRequest& o = it->order;
        // 不看未来：这根 K 线必须在订单提交之后才开始。
        if (o.instrument_id != id || it->submit_ns > bar.open_time_ns) {
            ++it;
            continue;
        }
        bool buy = o.side == Side::Buy;
        if (o.kind == OrderKind::Ioc) {
            // 开盘价往不利方向加滑点：先精确算出 开盘价 × (1 ± 滑点)，再往不利方向取整到 tick。
            // 买价只会往上取、卖价只会往下取，不会因为舍入少算滑点。
            __int128 exact =
                static_cast<__int128>(bar.open) * (kMoneyOne + (buy ? slip_rate : -slip_rate));
            std::int64_t whole = static_cast<std::int64_t>(exact / kMoneyOne); // 向下取整
            bool has_fraction = exact % kMoneyOne != 0;
            std::int64_t price = buy ? ceil_to_step(whole + (has_fraction ? 1 : 0), b->info.tick)
                                     : floor_to_step(whole, b->info.tick);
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
}

Money Sim::on_funding(std::uint32_t id, std::int64_t rate, std::int64_t mark_price) {
    Book* b = book(id);
    if (!b || b->position == 0)
        return 0;
    // 持仓价值带符号：多头为正。费率为正时多头付钱。
    Money value = notional(mark_price, b->info.price_exp, b->position, b->info.qty_exp);
    Money paid = mul_div_round(value, rate, kMoneyOne);
    cash_ -= paid;
    funding_ += paid;
    return paid;
}

} // namespace quant::sim

#include "quant/risk/circuit.hpp"

#include <algorithm>
#include <stdexcept>

namespace quant::risk {

using namespace core;

Circuits::Level& Circuits::at(Scope scope, std::uint32_t id) {
    auto it = std::find_if(levels_.begin(), levels_.end(),
                           [&](const Level& l) { return l.scope == scope && l.id == id; });
    if (it != levels_.end())
        return *it;
    return levels_.emplace_back(Level{.scope = scope, .id = id, .cause = {}});
}

void Circuits::escalate(std::uint32_t id, const Trigger& t, std::int64_t now) {
    if (t.state == CircuitState::Active)
        return;
    if (t.state == CircuitState::Unavailable)
        throw std::invalid_argument("「不可用」是自动状态，不能当熔断来切");
    Level& l = at(t.scope, id);
    CircuitState from = l.state();
    std::uint32_t bit = 1u << static_cast<unsigned>(t.reason);
    bool stricter = t.state > l.latched;
    bool new_reason = !(l.reasons & bit);
    if (!stricter && !new_reason)
        return;
    l.reasons |= bit;
    if (stricter) {
        l.latched = t.state;
        l.cause = t;
    }
    events_.push_back({now, id, from, l.state(), t});
}

void Circuits::resume(Scope scope, std::uint32_t id, std::int64_t now) {
    Level& l = at(scope, id);
    if (l.latched == CircuitState::Active)
        return;
    CircuitState from = l.state();
    l.latched = CircuitState::Active;
    l.reasons = 0;
    l.cause = {};
    events_.push_back({now, id, from, l.state(), {.scope = scope, .reason = Reason::Manual}});
}

void Circuits::set_automatic(Scope scope, std::uint32_t id, CircuitState state, Reason why,
                             std::int64_t now) {
    Level& l = at(scope, id);
    if (l.automatic == state)
        return;
    CircuitState from = l.state();
    l.automatic = state;
    events_.push_back({now, id, from, l.state(), {.scope = scope, .state = state, .reason = why}});
}

void Circuits::on_admin(const AdminCmd& c) {
    Trigger t{.scope = c.scope, .reason = Reason::Manual};
    switch (c.kind) {
    case AdminCmd::Kind::Halt:
        t.state = CircuitState::Halted;
        break;
    case AdminCmd::Kind::ReduceOnly:
        t.state = CircuitState::ReduceOnly;
        break;
    case AdminCmd::Kind::Flatten:
        t.state = CircuitState::Flatten;
        break;
    case AdminCmd::Kind::Resume:
        return resume(c.scope, c.scope_id, c.ts);
    case AdminCmd::Kind::EnableStrategy:
    case AdminCmd::Kind::DisableStrategy:
        return;
    }
    escalate(c.scope_id, t, c.ts);
}

void Circuits::on_md_status(const MdStatus& s) {
    if (s.instrument_id != 0)
        return;
    set_automatic(Scope::Venue, static_cast<std::uint32_t>(s.venue),
                  s.state == MdStatus::State::Unavailable ? CircuitState::Unavailable
                                                          : CircuitState::Active,
                  Reason::VenueUnavailable, s.recv_ts);
}

CircuitState Circuits::level(Scope scope, std::uint32_t id) const {
    for (const auto& l : levels_)
        if (l.scope == scope && l.id == id)
            return l.state();
    return CircuitState::Active;
}

bool Circuits::tripped(Scope scope, std::uint32_t id, Reason why) const {
    const std::uint32_t bit = 1u << static_cast<unsigned>(why);
    return std::any_of(levels_.begin(), levels_.end(), [&](const Level& l) {
        return l.scope == scope && l.id == id && (l.reasons & bit);
    });
}

CircuitState Circuits::effective(Venue venue, std::uint32_t account, std::uint32_t strategy) const {
    CircuitState s = CircuitState::Active;
    for (const auto& l : levels_) {
        bool mine = l.scope == Scope::All ||
                    (l.scope == Scope::Venue && l.id == static_cast<std::uint32_t>(venue)) ||
                    (l.scope == Scope::Account && l.id == account) ||
                    (l.scope == Scope::Strategy && l.id == strategy);
        if (mine)
            s = strictest(s, l.state());
    }
    return s;
}

const char* to_string(CircuitState s) {
    switch (s) {
    case CircuitState::Active:
        return "active";
    case CircuitState::ReduceOnly:
        return "reduce_only";
    case CircuitState::Halted:
        return "halted";
    case CircuitState::Flatten:
        return "flatten";
    case CircuitState::Unavailable:
        return "unavailable";
    }
    return "?";
}

const char* to_string(Reason r) {
    switch (r) {
    case Reason::Manual:
        return "manual";
    case Reason::DayLoss:
        return "day_loss";
    case Reason::Drawdown:
        return "drawdown";
    case Reason::MarginRatio:
        return "margin_ratio";
    case Reason::LiqDistance:
        return "liq_distance";
    case Reason::WalletFunds:
        return "wallet_funds";
    case Reason::UnknownOrder:
        return "unknown_order";
    case Reason::OrderNotFound:
        return "order_not_found";
    case Reason::StrategyTrap:
        return "strategy_trap";
    case Reason::ReconcileDiff:
        return "reconcile_diff";
    case Reason::RiskRejects:
        return "risk_rejects";
    case Reason::VenueRejects:
        return "venue_rejects";
    case Reason::VenueUnavailable:
        return "venue_unavailable";
    case Reason::Recovering:
        return "recovering";
    case Reason::StrategyOffline:
        return "strategy_offline";
    }
    return "?";
}

std::string describe(const CircuitEvent& e) {
    const Trigger& c = e.cause;
    std::string s;
    switch (c.scope) {
    case Scope::All:
        s = "all";
        break;
    case Scope::Venue:
        s = "venue:" + std::string(core::to_string(static_cast<Venue>(e.scope_id)));
        break;
    case Scope::Account:
        s = "account:" + std::to_string(e.scope_id);
        break;
    case Scope::Strategy:
        s = "strategy:" + std::to_string(e.scope_id);
        break;
    }
    s +=
        std::string(" ") + to_string(e.from) + " → " + to_string(e.to) + "，" + to_string(c.reason);
    if (c.instrument_id != 0)
        s += " 品种 " + std::to_string(c.instrument_id);

    auto with_limit = [&](auto format) {
        s += " " + format(c.value) + "（阈值 " + format(c.limit) + "）";
    };
    switch (c.reason) {
    case Reason::DayLoss:
    case Reason::Drawdown:
    case Reason::MarginRatio:
    case Reason::LiqDistance:
        with_limit([](std::int64_t v) { return format_fixed(v / 10'000, 2) + "%"; });
        break;
    case Reason::WalletFunds:
        with_limit([](std::int64_t v) { return format_fixed(v, kMoneyExp); });
        break;
    case Reason::UnknownOrder:
        with_limit([](std::int64_t v) { return std::to_string(v / 1'000'000'000) + " 秒"; });
        break;
    case Reason::RiskRejects:
    case Reason::VenueRejects:
        with_limit([](std::int64_t v) { return std::to_string(v) + " 次"; });
        break;
    case Reason::ReconcileDiff:
        s += " 交易所比本地多 " + std::to_string(c.value) + "（数量 raw）";
        break;
    default:
        break;
    }
    return s;
}

} // namespace quant::risk

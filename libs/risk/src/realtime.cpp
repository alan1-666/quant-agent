#include "quant/risk/realtime.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace quant::risk {

using namespace core;

namespace {
constexpr std::int64_t kDayNs = 86'400'000'000'000;
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
} // namespace

void validate(const RealtimeLimits& l) {
    auto check = [](const Rule& r, const char* name) {
        if (r.limit <= 0)
            throw std::invalid_argument(std::string("实时风控 ") + name + " 的阈值必须大于 0");
        if (r.state != CircuitState::ReduceOnly && r.state != CircuitState::Halted &&
            r.state != CircuitState::Flatten)
            throw std::invalid_argument(std::string("实时风控 ") + name +
                                        " 只能切到只减仓、停机或平仓");
    };
    check(l.day_loss, "day_loss");
    check(l.drawdown, "drawdown");
    check(l.margin_ratio, "margin_ratio");
    check(l.liq_distance, "liq_distance");
    check(l.unknown_order, "unknown_order");
    check(l.venue_rejects, "venue_rejects");
    if (l.max_funds <= 0)
        throw std::invalid_argument("实时风控 max_funds 必须大于 0");
}

void EquityMarks::update(std::int64_t now, Money equity) {
    std::int64_t today = now / kDayNs;
    if (day < 0)
        peak = equity;
    if (today > day) {
        day = today;
        day_start = equity;
    }
    peak = std::max(peak, equity);
}

std::int64_t ratio(std::int64_t part, std::int64_t whole) {
    if (part <= 0)
        return 0;
    if (whole <= 0)
        return kMax;
    __int128 r = static_cast<__int128>(part) * kMoneyOne / whole;
    return r > kMax ? kMax : static_cast<std::int64_t>(r);
}

void evaluate(const RealtimeLimits& lim, const Facts& f, std::vector<Trigger>& out) {
    auto at_least = [&](Scope scope, const Rule& r, Reason why, std::int64_t value,
                        std::uint32_t instrument = 0) {
        if (value >= r.limit)
            out.push_back({scope, r.state, why, value, r.limit, instrument});
    };
    // 差值用 128 位算再压回来：权益可能是负的，两个大数相减会溢出
    auto drop = [&](Money from) {
        __int128 d = static_cast<__int128>(from) - f.equity;
        return ratio(d > kMax ? kMax : static_cast<std::int64_t>(std::max<__int128>(d, 0)), from);
    };
    at_least(Scope::Strategy, lim.day_loss, Reason::DayLoss, drop(f.marks.day_start));
    at_least(Scope::Strategy, lim.drawdown, Reason::Drawdown, drop(f.marks.peak));
    at_least(Scope::Account, lim.margin_ratio, Reason::MarginRatio,
             ratio(f.maint_margin, f.equity));
    if (f.liq_distance <= lim.liq_distance.limit)
        out.push_back({Scope::Account, lim.liq_distance.state, Reason::LiqDistance, f.liq_distance,
                       lim.liq_distance.limit, f.liq_instrument});
    if (f.equity > lim.max_funds)
        out.push_back({Scope::Account, CircuitState::ReduceOnly, Reason::WalletFunds, f.equity,
                       lim.max_funds});
    // 查不到订单状态，说明这家场所的回报不可信，同场所的其他策略也受影响（架构文档 §5.1）
    at_least(Scope::Venue, lim.unknown_order, Reason::UnknownOrder, f.unknown_age_ns,
             f.unknown_instrument);
    if (f.trapped)
        out.push_back({.scope = Scope::Strategy,
                       .state = CircuitState::ReduceOnly,
                       .reason = Reason::StrategyTrap});
    if (f.reconcile_diff != 0)
        out.push_back({Scope::Account, CircuitState::Halted, Reason::ReconcileDiff,
                       f.reconcile_diff, 0, f.diff_instrument});
    at_least(Scope::Strategy, lim.venue_rejects, Reason::VenueRejects, f.venue_rejects);
}

} // namespace quant::risk

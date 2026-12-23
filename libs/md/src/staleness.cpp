#include "quant/md/staleness.hpp"

#include <algorithm>

#include "quant/md/bar_sequence.hpp"

namespace quant::md {

Staleness::Staleness(core::Venue venue, std::span<const std::uint32_t> instruments,
                     std::int64_t now_ns)
    : venue_(venue) {
    // 当作上一分钟的那根刚刚收到过
    const std::int64_t last_open = now_ns / kMinuteNs * kMinuteNs - kMinuteNs;
    for (std::uint32_t id : instruments)
        instruments_.emplace(id, Instrument{{}, last_open, {}});
}

void Staleness::on_bbo(std::uint32_t instrument_id, std::int64_t now_ns,
                       std::vector<core::MdStatus>& out) {
    auto& in = instruments_.at(instrument_id);
    in.last_bbo_ns = now_ns;
    check_one(instrument_id, in, now_ns, out);
}

void Staleness::on_kline(std::uint32_t instrument_id, std::int64_t open_time_ns,
                         std::int64_t now_ns, std::vector<core::MdStatus>& out) {
    auto& in = instruments_.at(instrument_id);
    in.last_open_ns = std::max(in.last_open_ns, open_time_ns); // 补来的旧线不往回退
    check_one(instrument_id, in, now_ns, out);
}

void Staleness::set_connected(bool connected, std::int64_t now_ns,
                              std::vector<core::MdStatus>& out) {
    // 断线前后的报价不能混着算：断开时盘口就不可信了，重连后要等到新报价才算正常，
    // 哪怕断了不到 10 秒。只在变化时清，重复调用不影响。
    if (connected != connected_)
        for (auto& [id, in] : instruments_)
            in.last_bbo_ns.reset();
    connected_ = connected;
    check(now_ns, out);
}

void Staleness::check(std::int64_t now_ns, std::vector<core::MdStatus>& out) {
    // 场所恢复时先报各品种、最后报场所：中间不会有一刻是「场所好了、品种还挂着断线前的 Ok」。
    // 场所断开时相反，先报场所。
    const State venue = connected_ ? State::Ok : State::Unavailable;
    if (!connected_)
        report(0, venue, venue_reported_, now_ns, out);
    for (auto& [id, in] : instruments_)
        check_one(id, in, now_ns, out);
    if (connected_)
        report(0, venue, venue_reported_, now_ns, out);
}

void Staleness::check_one(std::uint32_t id, Instrument& in, std::int64_t now_ns,
                          std::vector<core::MdStatus>& out) const {
    const bool bbo_ok = in.last_bbo_ns && now_ns - *in.last_bbo_ns <= kBboStaleNs;
    // 下一根在上一根开盘后 1 分钟开盘、2 分钟收盘
    const bool kline_ok = now_ns - (in.last_open_ns + 2 * kMinuteNs) <= kKlineLateNs;
    report(id, bbo_ok && kline_ok ? State::Ok : State::Stale, in.reported, now_ns, out);
}

void Staleness::report(std::uint32_t id, State state, std::optional<State>& reported,
                       std::int64_t now_ns, std::vector<core::MdStatus>& out) const {
    if (reported == state)
        return;
    reported = state;
    out.push_back({now_ns, venue_, id, state, 0});
}

} // namespace quant::md

#include "quant/md/bar_sequence.hpp"

#include <stdexcept>
#include <string>

namespace quant::md {
namespace {

// 只比内容。收到时间、是不是补的，两次本来就不同。
bool same_content(const core::Kline& a, const core::Kline& b) {
    return a.open == b.open && a.high == b.high && a.low == b.low && a.close == b.close &&
           a.volume == b.volume && a.liquidity == b.liquidity && a.gas_price_wei == b.gas_price_wei;
}

} // namespace

BarSequence::BarSequence(std::uint32_t instrument_id, std::int64_t first_open_ns)
    : instrument_id_(instrument_id), next_open_ns_(first_open_ns) {
    if (first_open_ns < 0 || first_open_ns % kMinuteNs != 0)
        throw std::invalid_argument("K 线的起点不在整分钟上：" + std::to_string(first_open_ns));
}

BarSequence::Result BarSequence::push(const core::Kline& bar, std::vector<core::Kline>& out) {
    if (bar.instrument_id != instrument_id_)
        throw std::invalid_argument("品种 " + std::to_string(instrument_id_) +
                                    " 的序列收到了品种 " + std::to_string(bar.instrument_id) +
                                    " 的 K 线");
    if (bar.open_time_ns <= 0 || bar.open_time_ns % kMinuteNs != 0)
        throw std::invalid_argument("K 线的开盘时间不在整分钟上：" +
                                    std::to_string(bar.open_time_ns));
    if (next_open_ns_ == 0)
        next_open_ns_ = bar.open_time_ns;
    if (bar.open_time_ns < next_open_ns_) {
        const auto age = static_cast<std::uint64_t>((next_open_ns_ - bar.open_time_ns) / kMinuteNs);
        return duplicate(age <= released_.size() ? &released_[released_.size() - age] : nullptr,
                         bar);
    }
    if (bar.open_time_ns > next_open_ns_) {
        const auto [it, inserted] = held_.emplace(bar.open_time_ns, bar);
        return inserted ? Result::Held : duplicate(&it->second, bar);
    }
    release(bar, out);
    // 洞补上了，后面存着的能接上几根就放几根
    while (!held_.empty() && held_.begin()->first == next_open_ns_) {
        release(held_.begin()->second, out);
        held_.erase(held_.begin());
    }
    return Result::Released;
}

std::optional<Gap> BarSequence::gap() const {
    if (held_.empty())
        return std::nullopt;
    return Gap{next_open_ns_, held_.begin()->first};
}

void BarSequence::release(const core::Kline& bar, std::vector<core::Kline>& out) {
    out.push_back(bar);
    released_.push_back(bar);
    if (released_.size() > kHistory)
        released_.pop_front();
    next_open_ns_ += kMinuteNs;
}

BarSequence::Result BarSequence::duplicate(const core::Kline* existing, const core::Kline& bar) {
    ++duplicates_;
    if (existing == nullptr || same_content(*existing, bar))
        return Result::Duplicate;
    ++conflicts_;
    return Result::Conflict;
}

} // namespace quant::md

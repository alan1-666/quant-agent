#include "strategy_host.hpp"

#include <algorithm>
#include <string>

namespace quant::backtest {

using namespace core;

StrategyHost::StrategyHost(std::span<const std::uint8_t> wasm, std::span<const Instrument> refdata,
                           wasm::Limits limits)
    : module_(wasm, limits) {
    for (std::uint32_t id : spec().instruments) {
        auto it = std::find_if(refdata.begin(), refdata.end(),
                               [&](const Instrument& i) { return i.id == id; });
        if (it == refdata.end())
            throw wasm::StrategyError("refdata 里没有策略要的品种 " + std::to_string(id));
        instruments_.push_back(*it);
        // 一个账户只在一个场所，实盘上配不出跨场所的策略。在回测和交易进程都要经过的这里拦，
        // 免得研究做完、上了模拟盘才发现
        if (const auto& first = instruments_.front(); it->venue != first.venue)
            throw wasm::StrategyError("一个策略只能用一个场所的品种，" + std::to_string(first.id) +
                                      " 在 " + first.venue + "，" + std::to_string(id) + " 在 " +
                                      it->venue);
    }
    if (spot() && spec().rolling)
        throw wasm::StrategyError("成员会变的策略只能用永续");
    inputs_.reserve(instruments_.size());
}

void StrategyHost::begin(std::int64_t open_time_ns) {
    open_time_ns_ = open_time_ns;
    inputs_.clear();
}

void StrategyHost::add(std::size_t index, const HostBar& b) {
    const Instrument& info = instruments_[index];
    if (!listed(info, open_time_ns_))
        return;
    int pe = info.price_exp;
    inputs_.push_back({info.id, 0, open_time_ns_, to_double(b.open, pe), to_double(b.high, pe),
                       to_double(b.low, pe), to_double(b.close, pe), b.volume,
                       to_double(b.funding_rate, kMoneyExp), b.position_weight});
}

void StrategyHost::call(std::int64_t now_ns, bool warmup) {
    auto out = module_.on_bar(now_ns, inputs_, warmup);
    targets_.assign(out.begin(), out.end());
    if (!spot())
        return;
    for (const auto& t : targets_)
        if (t.weight < 0)
            throw wasm::StrategyError("品种 " + std::to_string(t.instrument_id) +
                                      " 是现货，目标仓位不能是负数");
}

// 要这根线开盘和收盘时都在名单里，目标才算数。
void StrategyHost::apply_members(std::int64_t now_ns) {
    for (const auto& i : instruments_) {
        const bool was = listed(i, open_time_ns_), is = listed(i, now_ns);
        if (was && is)
            continue;
        std::erase_if(targets_, [&](const wasm::Target& t) { return t.instrument_id == i.id; });
        if (was) // 策略自己要到下一次算的时候才知道它走了，日线的策略就是再拿一整天
            targets_.push_back({i.id, 0.0});
    }
}

} // namespace quant::backtest

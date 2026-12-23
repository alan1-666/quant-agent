#include "strategy_host.hpp"

#include <algorithm>
#include <string>

namespace quant::backtest {

using namespace core;

StrategyHost::StrategyHost(std::span<const std::uint8_t> wasm, std::span<const Instrument> refdata)
    : module_(wasm) {
    for (std::uint32_t id : spec().instruments) {
        auto it = std::find_if(refdata.begin(), refdata.end(),
                               [&](const Instrument& i) { return i.id == id; });
        if (it == refdata.end())
            throw wasm::StrategyError("refdata 里没有策略要的品种 " + std::to_string(id));
        instruments_.push_back(*it);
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

} // namespace quant::backtest

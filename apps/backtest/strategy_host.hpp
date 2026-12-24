#pragma once

// 策略实例，加上「怎么喂给它、怎么检查它的输出」。回测和交易进程共用这一份，
// 所以两边看到的输入逐位相同，合不合法的判断也相同（架构文档 §4.3）。
//
// 每一分钟：begin，然后按声明的顺序给每个有数据的品种 add 一次，最后 run。
// 某个品种这一分钟没有数据就不 add，相当于它停牌。怎么算「没有数据」由调用方定。
//
// 成员会变的策略，品种在不在名单里也由这里说了算（refdata 里的 members）。研究用的行情只有
// 在名单里的那几段，实盘的行情一直都有。只有一边认名单，两边选币的范围就不同，跑的不是同一个
// 组合。所以段外的线不喂给策略，段外的目标不生效；一段在这一分钟收盘时结束，就给一个 0。

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "quant/core/refdata.hpp"
#include "quant/wasm/strategy_module.hpp"

namespace quant::backtest {

struct HostBar {
    std::int64_t open{}, high{}, low{}, close{}; // raw
    double volume{};                             // 基础币
    std::int64_t funding_rate{};                 // 最近一次结算的费率，10^-8
    double position_weight{};
};

class StrategyHost {
public:
    // 模块装不上抛 wasm::LoadError。声明的品种不在 refdata 里、不在同一个场所、成员会变却用现货，
    // 抛 StrategyError。
    StrategyHost(std::span<const std::uint8_t> wasm, std::span<const core::Instrument> refdata,
                 wasm::Limits limits = {});

    const wasm::Spec& spec() const { return module_.spec(); }
    // 顺序和策略声明的一致。
    const std::vector<core::Instrument>& instruments() const { return instruments_; }
    bool spot() const { return instruments_.front().kind == core::Kind::Spot; }
    // at 起（含）这个品种最早在名单里的时刻，以后都不在是 INT64_MAX。
    // 成员固定的策略不看名单，返回 at。
    std::int64_t next_listed(const core::Instrument& i, std::int64_t at) const {
        return spec().rolling ? i.next_listed(at) : at;
    }
    bool listed(const core::Instrument& i, std::int64_t at) const {
        return next_listed(i, at) == at;
    }
    void set_input_log(wasm::InputLogWriter* log) { module_.set_input_log(log); }

    void begin(std::int64_t open_time_ns);
    void add(std::size_t index, const HostBar& bar);
    // now_ns 是这一分钟收盘的时刻。online(品种号) 说这个品种现在能不能交易，
    // 不能交易的（没上线、已下线）目标不生效，从结果里去掉。
    // last：回测的最后一分钟。一直拿到最后的不算离开名单，和引擎的约定一样，不补 0。
    // 返回的内容下一次 run 之前有效。出错抛 StrategyError，之后这个对象不能再用。
    template <class Online>
    std::span<const wasm::Target> run(std::int64_t now_ns, bool warmup, Online online,
                                      bool last = false) {
        call(now_ns, warmup);
        if (!last)
            apply_members(now_ns);
        std::erase_if(targets_, [&](const wasm::Target& t) { return !online(t.instrument_id); });
        return targets_;
    }

private:
    void call(std::int64_t now_ns, bool warmup);
    void apply_members(std::int64_t now_ns);

    wasm::StrategyModule module_;
    std::vector<core::Instrument> instruments_;
    std::int64_t open_time_ns_ = 0;
    std::vector<wasm::layout::BarInput> inputs_;
    std::vector<wasm::Target> targets_;
};

} // namespace quant::backtest

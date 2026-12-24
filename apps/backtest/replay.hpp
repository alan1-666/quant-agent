#pragma once

// 重放：把策略输入日志里的每次输入原样喂给同一个 .wasm，取回目标仓位（架构文档 §7.3 第 2 项）。
// 没有行情、没有撮合。持仓比例就在输入里，所以读不读 position_weight 的策略都能重放。
// 输出是模块自己说的，没有经过 StrategyHost：品种离开名单时补的 0 不在里面。

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "engine.hpp"
#include "quant/core/refdata.hpp"
#include "quant/wasm/input_log.hpp"

namespace quant::backtest {

struct ReplayResult {
    struct Call {
        std::int64_t ts_ns{};
        std::int64_t boot{};      // 第几次启动，从 1 起
        std::int64_t warmup{};    // 1：预热，输出被丢弃
        std::int64_t n_targets{}; // 0：沿用上一次的目标；-1：策略这一次出错了
    };
    struct Trap {
        std::int64_t ts_ns{};
        std::string what;
    };
    wasm::InputLogHeader header;
    bool rolling{}; // 模块声明了成员会变。拿去和交易进程比的时候，要看品种在不在名单里
    std::map<std::uint32_t, std::vector<core::Member>> members; // 品种 → 成员段，rolling 才有
    std::size_t boots{};
    std::uint64_t tail_bytes{}; // 日志末尾写了一半的那条
    std::vector<Call> calls;
    std::vector<TargetChange> targets; // 每次输出的全部目标，不只是变化的；顺序就是策略给出的顺序
    std::vector<Trap> traps;
};

// .wasm 的 sha256 或约定版本和日志对不上、日志损坏抛 std::runtime_error，模块装不上抛 LoadError。
// 策略当时就出了错的，重放时会在同一处再出错：记进 traps，接着从下一个重启标记往后放。
// 成员会变的策略要给 refdata，成员段从那里抄进结果，不影响重放本身。
ReplayResult replay(const std::filesystem::path& strategy, const std::filesystem::path& log,
                    const std::filesystem::path& refdata = {});

// 写出 targets/（ts_ns、instrument_id、weight）、calls/（列名同 Call）和 replay.json。
// targets 按 calls 的顺序排，每次调用占 n_targets 行。
void write(const ReplayResult& result, const std::filesystem::path& out_dir);

} // namespace quant::backtest

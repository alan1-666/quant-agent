#pragma once

// 宿主和策略模块之间的二进制约定，C++ 一侧。
// 唯一的定义在 sdk/src/abi.rs；这里的大小和偏移必须和那边的断言是同一组数字。
// 改任何一个字段都要两边一起改，并把 kAbiVersion 加一。

#include <cstddef>
#include <cstdint>

namespace quant::wasm::layout {

inline constexpr std::uint32_t kAbiVersion = 3;
inline constexpr std::uint32_t kFlagWarmup = 1;
inline constexpr std::uint32_t kFlagRolling = 1; // SpecHeader::flags：成员会变
// BarInput::flags 的低 2 位：下一件公司行动是哪一种，0 是没有。其余的位现在都是 0
inline constexpr std::uint32_t kActionDividend = 1, kActionSplit = 2;

struct SpecHeader {
    std::uint32_t abi_version;
    std::uint32_t bar_minutes;
    std::uint32_t warmup_bars;
    std::uint32_t n_instruments;
    std::uint32_t flags;
};

struct InputHeader {
    std::int64_t now_ns;
    std::uint32_t n_bars;
    std::uint32_t flags;
};

struct BarInput {
    std::uint32_t instrument_id;
    std::uint32_t flags;
    std::int64_t open_time_ns;
    double open;
    double high;
    double low;
    double close;
    double volume;
    double funding_rate;
    double position_weight;
    std::int64_t action_ns{};
    double action_ratio{};
};

struct OutputHeader {
    std::uint32_t n_targets;
    std::uint32_t reserved;
};

struct Target {
    std::uint32_t instrument_id;
    std::uint32_t reserved;
    double weight;
};

static_assert(sizeof(SpecHeader) == 20 && offsetof(SpecHeader, n_instruments) == 12 &&
              offsetof(SpecHeader, flags) == 16);
static_assert(sizeof(InputHeader) == 16 && offsetof(InputHeader, n_bars) == 8 &&
              offsetof(InputHeader, flags) == 12);
static_assert(sizeof(BarInput) == 88 && offsetof(BarInput, flags) == 4 &&
              offsetof(BarInput, open_time_ns) == 8);
static_assert(offsetof(BarInput, open) == 16 && offsetof(BarInput, close) == 40);
static_assert(offsetof(BarInput, volume) == 48 && offsetof(BarInput, funding_rate) == 56);
static_assert(offsetof(BarInput, position_weight) == 64);
static_assert(offsetof(BarInput, action_ns) == 72 && offsetof(BarInput, action_ratio) == 80);
static_assert(sizeof(OutputHeader) == 8);
static_assert(sizeof(Target) == 16 && offsetof(Target, weight) == 8);

} // namespace quant::wasm::layout

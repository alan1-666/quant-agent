#pragma once

// 一个品种的 1 分钟线排序去重（架构文档 §3）。
//
// 实时推来的和 REST 补来的线，不管什么顺序、重复几次，都喂给 push；放出来的一定是一分钟一根、
// 时间严格递增、没有洞、没有重复。中间缺了就先把后面的存着，由调用方按 gap() 去补。
//
// 有洞时宁可停住也不跳过去：策略的指标是按「每分钟一根」算的，少一根后面全错。
// 所以某一分钟交易所真的没有数据时，由各场所的接入代码自己补一根平的线喂进来，这里不猜。

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <vector>

#include "quant/core/msg.hpp"

namespace quant::md {

inline constexpr std::int64_t kMinuteNs = 60'000'000'000;

// 要补的开盘时间范围 [from_ns, to_ns)。
struct Gap {
    std::int64_t from_ns{};
    std::int64_t to_ns{};
    friend bool operator==(const Gap&, const Gap&) = default;
};

class BarSequence {
public:
    enum class Result {
        Released,  // 放出了一根或几根
        Held,      // 前面有洞，先存着
        Duplicate, // 这一分钟已经有了，丢弃
        Conflict,  // 这一分钟已经有了，而且内容不同：保留先来的，计数。调用方应当记日志
    };

    // first_open_ns 是第一根该放出的线的开盘时间，更早的都当重复丢弃；
    // 0 表示不指定，以收到的第一根为起点。
    explicit BarSequence(std::uint32_t instrument_id, std::int64_t first_open_ns = 0);

    // 能放出的按顺序追加到 out。品种不对，或者开盘时间不在整分钟上，抛 std::invalid_argument。
    Result push(const core::Kline& bar, std::vector<core::Kline>& out);

    // 现在最靠前的一个洞；没有就是空。补数请求在路上时它一直都在，不要重复发请求。
    std::optional<Gap> gap() const;

    // 下一根该放出的开盘时间，还不知道起点时是 0。重连之后不用等到实时的线来了才发现有洞：
    // 直接补 [next_open_ns(), 当前这一分钟的开头) 就行。
    std::int64_t next_open_ns() const { return next_open_ns_; }

    std::uint64_t duplicates() const { return duplicates_; } // 包括内容不同的
    std::uint64_t conflicts() const { return conflicts_; }

    // 记住最近放出的这么多根，用来核对重复的内容。比这更早的重复只计入 duplicates，不核对内容。
    static constexpr std::size_t kHistory = 1440;

private:
    void release(const core::Kline& bar, std::vector<core::Kline>& out);
    Result duplicate(const core::Kline* existing, const core::Kline& bar);

    std::uint32_t instrument_id_;
    std::int64_t next_open_ns_;
    std::map<std::int64_t, core::Kline> held_; // 洞后面的线，按开盘时间
    std::deque<core::Kline> released_;         // 连续的，末尾那根是 next_open_ns_ 的前一分钟
    std::uint64_t duplicates_ = 0, conflicts_ = 0;
};

} // namespace quant::md

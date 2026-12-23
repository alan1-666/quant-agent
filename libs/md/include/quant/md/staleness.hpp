#pragma once

// 一个场所的行情陈旧检测（架构文档 §3），产出 MdStatus。
//
// 分两级，互相独立地报，收的一方取较坏的那个：
//   品种（instrument_id 是它自己）：Ok 或 Stale。
//     Stale：Bbo 超过 10 秒没更新，K 线收盘后超过 5 秒还没到，或者（重）连上以后还没收到新的 Bbo。
//   整个场所（instrument_id = 0）：Ok 或 Unavailable，断开连接就是 Unavailable。
// 只在变化时产出。第一次调用时会把当前状态全部报一遍，此前一律不能当作正常。
//
// 时间都由调用方传入。除了数据到达和连接变化，还要定时（每秒一次就够）调 check：
// 「没有消息」本身不会触发任何回调。

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "quant/core/msg.hpp"

namespace quant::md {

inline constexpr std::int64_t kBboStaleNs = 10'000'000'000;
inline constexpr std::int64_t kKlineLateNs = 5'000'000'000;

class Staleness {
public:
    // 启动那一刻之前收盘的 K 线不算迟到，从启动后收盘的第一根开始查。
    Staleness(core::Venue venue, std::span<const std::uint32_t> instruments, std::int64_t now_ns);

    // 没登记过的品种抛 std::out_of_range。
    void on_bbo(std::uint32_t instrument_id, std::int64_t now_ns, std::vector<core::MdStatus>& out);
    // 应当在 BarSequence 放出之后才调：有洞时后面的线虽然到了，策略还看不到，仍然算陈旧。
    void on_kline(std::uint32_t instrument_id, std::int64_t open_time_ns, std::int64_t now_ns,
                  std::vector<core::MdStatus>& out);
    void set_connected(bool connected, std::int64_t now_ns, std::vector<core::MdStatus>& out);
    void check(std::int64_t now_ns, std::vector<core::MdStatus>& out);

private:
    using State = core::MdStatus::State;
    struct Instrument {
        std::optional<std::int64_t> last_bbo_ns;
        std::int64_t last_open_ns; // 最新一根 K 线的开盘时间
        std::optional<State> reported;
    };
    void report(std::uint32_t id, State state, std::optional<State>& reported, std::int64_t now_ns,
                std::vector<core::MdStatus>& out) const;
    void check_one(std::uint32_t id, Instrument& in, std::int64_t now_ns,
                   std::vector<core::MdStatus>& out) const;

    core::Venue venue_;
    bool connected_ = false;
    std::optional<State> venue_reported_;
    std::map<std::uint32_t, Instrument> instruments_; // 用 map 是为了每次产出的顺序固定
};

} // namespace quant::md

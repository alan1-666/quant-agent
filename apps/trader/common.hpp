#pragma once

// 交易进程各个线程共用的小东西：队列、日志、事件、消息。

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "quant/core/clock.hpp"
#include "quant/core/msg.hpp"
#include "quant/core/spsc_ring.hpp"
#include "quant/risk/circuit.hpp"
#include "quant/risk/realtime.hpp"

namespace quant::trader {

using core::Money;

inline constexpr std::int64_t kSecondNs = 1'000'000'000, kMinuteNs = 60 * kSecondNs,
                              kHourNs = 60 * kMinuteNs;

// UTC 纳秒。只有测试才换成别的：一分钟一根线，按真实时间测不完。
using Clock = std::function<std::int64_t()>;

// 一行日志写到 stderr，前面带线程名。只在冷路径上调。
void log(const char* thread, const std::string& text);

// 记日志并立刻退出进程，由 systemd 拉起，重启后按交易所的状态恢复。
// 不跑析构：走到这里时别的线程可能已经卡死，等它们收尾等于不退出。
[[noreturn]] void fatal(const char* thread, const std::string& why);

// spsc_ring 加上深度和丢弃的计数。push 只能在一个线程调，pop 只能在另一个线程调。
template <class T, std::size_t N> class Queue {
public:
    explicit Queue(const char* name) : name_(name) {}
    bool try_push(const T& v) {
        if (!ring_.try_push(v)) {
            bump(dropped_);
            return false;
        }
        bump(pushed_);
        return true;
    }
    // 满了说明消费方已经卡死。这些消息一条都不能丢，所以不丢、不等，直接退出。
    void push(const T& v) {
        if (!try_push(v))
            fatal(name_, "队列满了，消费方卡死，退出");
    }
    // 给一口气能出几万条的生产方用：对方只是一时跟不上，过了半就等它一下，5 秒还下不来才当它卡死。
    // stop 变成真说明没有人取了，放弃，返回 false。
    bool push_waiting(const T& v, const std::atomic<bool>& stop) {
        const std::int64_t deadline = core::mono_now_ns() + 5 * kSecondNs;
        while (depth() > N / 2) {
            if (stop)
                return false;
            if (core::mono_now_ns() > deadline)
                fatal(name_, "等了 5 秒，消费方一直没跟上，当它卡死，退出");
            std::this_thread::yield();
        }
        push(v);
        return true;
    }
    bool try_pop(T& out) {
        if (!ring_.try_pop(out))
            return false;
        bump(popped_);
        return true;
    }
    const char* name() const { return name_; }
    std::uint64_t depth() const {
        const auto out = popped_.load(std::memory_order_acquire);
        const auto in = pushed_.load(std::memory_order_acquire);
        return in > out ? in - out : 0; // 计数比入队晚一步，对方可能已经取走了
    }
    std::uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    static void bump(std::atomic<std::uint64_t>& a) { // 只有一个线程写，不用 fetch_add
        a.store(a.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    const char* name_;
    core::spsc_ring<T, N> ring_;
    alignas(core::kCacheLine) std::atomic<std::uint64_t> pushed_{0}, dropped_{0};
    alignas(core::kCacheLine) std::atomic<std::uint64_t> popped_{0};
};

// 每个线程报一次活。mono 给看门狗；idle_at 是「看过一遍，什么都没有」时的时钟，测试靠它等处理完。
struct alignas(core::kCacheLine) Heartbeat {
    std::atomic<std::int64_t> mono{0};
    std::atomic<std::int64_t> idle_at{0};
};

// 加载一个策略时定下来的东西。核心线程据此建账户，重放时也靠它重建。
struct AccountSpec {
    std::uint32_t strategy_id{};
    std::uint32_t account_id{};
    Money capital{};
    std::int64_t leverage_bp{};
    std::uint32_t bar_minutes{};
    std::vector<std::uint32_t> instruments;
    // 下面由核心线程填，写进重放用的记录
    std::uint32_t start_sec{}; // 编订单号用
    bool disabled = false;
    risk::EquityMarks marks;
    std::map<std::uint32_t, std::int64_t> leftovers; // 见 oms::AccountConfig
    friend bool operator==(const AccountSpec& a, const AccountSpec& b) {
        return a.strategy_id == b.strategy_id && a.account_id == b.account_id &&
               a.capital == b.capital && a.leverage_bp == b.leverage_bp &&
               a.bar_minutes == b.bar_minutes && a.instruments == b.instruments;
    }
};

// 网关、策略发给核心线程，网关发给策略线程的。
// mono_ns 是「源头那一帧收到的时刻」（单调时钟），0 表示没有，延迟打点用，不影响任何决定。
struct Stamped {
    core::Msg msg;
    std::int64_t mono_ns{};
};
struct FromStrategy {
    core::Msg msg;
    std::int64_t mono_ns{};
    const AccountSpec* spec{}; // 只有加载策略时有，由核心线程释放
};

// ---- core → admin：定长、按值传 ----

struct AccountView { // 每秒一条，变化时也发
    std::int64_t ts{};
    std::uint32_t account_id{}, strategy_id{};
    core::Venue venue{};
    std::uint8_t phase{};
    risk::CircuitState state{};
    bool disabled{}, removed{}; // removed：已经下线，这是最后一条
    std::uint32_t start_sec{};  // 编订单号用的秒数，存盘后重启不会重复
    Money equity{};
    risk::EquityMarks marks;
    std::uint64_t orders{}, risk_rejects{}, venue_rejects{}, unexpected_reports{}, timeouts{},
        pauses{};
    std::uint64_t recovery_retries{}, late_targets{}, bad_targets{}, snapshot_timeouts{},
        bad_snapshots{}, late_snapshots{}, reconcile_skipped{};
};
struct PositionView {
    std::int64_t ts{};
    std::uint32_t account_id{}, instrument_id{};
    std::int64_t position{}, venue_diff{};
    double weight{};
};
struct FillView {
    std::uint32_t strategy_id{};
    core::Exec exec;
};
struct FundingView { // 按收到结算消息时的持仓算的资金费
    std::uint32_t account_id{};
    Money paid{};
};
struct LeftoverView { // 下线的账户里还剩一点平不掉的。跟在 removed 的 AccountView
                      // 后面，一个品种一条
    std::int64_t ts{};
    std::uint32_t account_id{}, instrument_id{};
    std::int64_t position{};
};
struct EquityView { // 每分钟一条，落库用
    std::int64_t ts{};
    std::uint32_t account_id{}, strategy_id{};
    Money equity{};
};
struct LevelView { // 一级熔断现在的样子
    risk::Circuits::Level level;
};
struct CoreStats {
    std::uint64_t bad_admin_cmds{};
};
using CoreOut = std::variant<AccountView, PositionView, FillView, FundingView, LeftoverView,
                             EquityView, LevelView, risk::CircuitEvent, CoreStats>;
static_assert(std::is_trivially_copyable_v<CoreOut>);

// 事件：写进结果文件，也打一行日志。都是冷路径，用锁。核心线程不用它，走上面的队列。
struct Event {
    std::int64_t ts{};
    std::string kind, scope;
    nlohmann::json detail = nlohmann::json::object();
};
class Events {
public:
    void add(const char* thread, Event e);
    std::vector<Event> take() {
        std::lock_guard lock(m_);
        return std::exchange(list_, {});
    }

private:
    std::mutex m_;
    std::vector<Event> list_;
};

// 先写临时文件、落盘、再改名：任何时候断电，留下的要么是旧的一整份，要么是新的一整份。
// 写不成抛 std::runtime_error。
void write_atomically(const std::string& path, const std::string& content);
std::string read_all(const std::string& path); // 打不开抛 std::runtime_error

// 正在运行的这个程序文件的 sha256。两次运行这个值相同，就一定是同一份代码。
std::string build_hash();

std::string scope_name(core::AdminCmd::Scope scope,
                       std::uint32_t id); // strategy:3、venue:binance_um

} // namespace quant::trader

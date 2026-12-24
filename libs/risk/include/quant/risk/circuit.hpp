#pragma once

// 熔断状态，按范围分四级管：全局、场所、账户、策略（架构文档
// §6.2）。一张订单同时落在四个范围里，取最严的。
//
// 每一级里有两个状态，分开记：
//   latched    规则或人触发的。只会变严，只有人能恢复。
//   automatic  自己来自己走的：场所不可用、重启恢复、策略停用。它解除时不动 latched，
//              所以「断线好了」不会顺手把「亏损超限」也放开。
//
// 整个进程共用一个 Circuits 对象，几个 Oms 都读它。只在 core 线程上用。

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/risk/risk.hpp"

namespace quant::risk {

using Scope = core::AdminCmd::Scope;

enum class Reason : std::uint8_t {
    Manual,           // 人工命令
    DayLoss,          // 当日亏损
    Drawdown,         // 从峰值的回撤
    MarginRatio,      // 维持保证金 ÷ 权益
    LiqDistance,      // 标记价离强平价的距离
    WalletFunds,      // 链上地址里的资金超过上限
    UnknownOrder,     // 有订单太久查不到状态
    OrderNotFound,    // 我们发出去的单，交易所说没有
    StrategyTrap,     // 策略模块出错
    ReconcileDiff,    // 持仓和交易所对不上
    RiskRejects,      // 连续被事前风控拒单
    VenueRejects,     // 连续被交易所拒单
    VenueUnavailable, // 场所不可用（自动进出）
    Recovering,       // 重启恢复中（自动进出）
    StrategyOffline,  // 策略被停用，或者正在下线：平仓（自动进出）
};

// 一条规则触发的结果：哪一级、切到什么状态、为什么、实际值和阈值。
// 数值的单位跟着原因走：比例是 10^-8，时间是纳秒，金额是 Money，差额是数量 raw，其余是次数。
struct Trigger {
    Scope scope{};
    CircuitState state{};
    Reason reason{};
    std::int64_t value{};
    std::int64_t limit{};
    std::uint32_t instrument_id{}; // 和具体品种有关时才填
};

struct CircuitEvent {
    std::int64_t ts_ns{};
    std::uint32_t scope_id{};
    CircuitState from{}, to{}; // 这一级自己的状态，不是四级合起来的
    Trigger cause;             // cause.state 是规则要求的状态
};

class Circuits {
public:
    struct Level {
        Scope scope{};
        std::uint32_t id{};
        CircuitState latched = CircuitState::Active;
        CircuitState automatic = CircuitState::Active;
        Trigger cause;             // 最近一次让 latched 变严的原因
        std::uint32_t reasons = 0; // 恢复之前触发过哪些原因，按 Reason 的值记位
        CircuitState state() const { return strictest(latched, automatic); }
    };

    // 降级。只会变严。同一个原因持续成立时每次都可以调，只在第一次出事件。
    // 状态没变但多了一个新原因，也出事件：策略已经因为亏损降级，之后又出错，两件事都要告警。
    void escalate(std::uint32_t id, const Trigger& t, std::int64_t now_ns);
    // 人工恢复这一级。别的级不动；自动状态也不动。
    void resume(Scope scope, std::uint32_t id, std::int64_t now_ns);
    // 设置自动状态，可以变松。
    void set_automatic(Scope scope, std::uint32_t id, CircuitState state, Reason why,
                       std::int64_t now_ns);

    // 人工命令。启停策略不归这里管，忽略。
    void on_admin(const core::AdminCmd& cmd);
    // 整个场所的状态。单个品种的陈旧和停牌由 Oms 自己处理。
    void on_md_status(const core::MdStatus& s);

    CircuitState level(Scope scope, std::uint32_t id) const;
    // 这一级从上次恢复到现在，有没有因为 why 触发过。最严的那次是别的原因也算。
    bool tripped(Scope scope, std::uint32_t id, Reason why) const;
    // 四级合起来，取最严。
    CircuitState effective(core::Venue venue, std::uint32_t account_id,
                           std::uint32_t strategy_id) const;

    std::vector<CircuitEvent> take_events() { return std::exchange(events_, {}); }
    // 落盘和展示用。进程重启等于忘掉所有熔断，所以外层要把 latched 不是 Active 的存下来，
    // 重启后先对每一条调 escalate(id, cause)，否则「恢复只能人工」会被一次崩溃绕过去。
    std::span<const Level> levels() const { return levels_; }

private:
    Level& at(Scope scope, std::uint32_t id);
    std::vector<Level> levels_; // 只有出过事的级才在里面，一般是空的
    std::vector<CircuitEvent> events_;
};

const char* to_string(CircuitState s);
const char* to_string(Reason r);
// 给告警看的一句话，数值带单位。
std::string describe(const CircuitEvent& e);

} // namespace quant::risk

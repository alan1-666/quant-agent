#pragma once

// 实时风控：第 2 层规则（架构文档 §6.1）。由 core 线程在每次定时和每条账户消息之后算一遍。
// evaluate 是纯函数：事实和阈值进来，触发了哪些规则出去。状态变化由 Circuits 管。
//
// 比例一律是 10^-8（0.03 = 3'000'000），全程整数。

#include <cstdint>
#include <limits>
#include <vector>

#include "quant/risk/circuit.hpp"

namespace quant::risk {

// 到了 limit（包括刚好等于）就切到 state。
struct Rule {
    std::int64_t limit{};
    CircuitState state{};
};

// 每个策略一份，要单独覆盖哪条就改哪个字段。
struct RealtimeLimits {
    Rule day_loss{3'000'000, CircuitState::ReduceOnly};           // 比 UTC 当日开始时跌了 3%
    Rule drawdown{10'000'000, CircuitState::Halted};              // 从峰值跌了 10%
    Rule margin_ratio{50'000'000, CircuitState::ReduceOnly};      // 维持保证金占到权益的 50%
    Rule liq_distance{5'000'000, CircuitState::Flatten};          // 标记价离强平价不到 5%
    Rule unknown_order{30'000'000'000, CircuitState::ReduceOnly}; // 订单 30 秒还查不到状态
    Rule venue_rejects{10, CircuitState::ReduceOnly};             // 连续被交易所拒 10 次
    // 账户里最多放多少钱，超过就只许减仓。给链上钱包用：私钥泄露时最多丢这么多。
    Money max_funds = std::numeric_limits<Money>::max();
};
// 阈值不是正数，或者状态不是三种熔断之一，抛 std::invalid_argument。
void validate(const RealtimeLimits& limits);

// 当日亏损和回撤的参照点。外层要存盘并在重启后填回来，否则重启一次就等于重新开始算。
// 峰值只涨不跌，唯一的例外是人恢复一个因为回撤锁住的策略：从那时的权益重新算起，见 Desk::on。
// ponytail: 不认识出入金。提走 10% 会被当成回撤而停机（偏安全），人恢复一次就好；转入会抬高参照点。
// 要常态出入金时，加一个按转账金额平移参照点的入口。
struct EquityMarks {
    std::int64_t day = -1; // UTC 的第几天，-1 表示还没有
    Money day_start{};     // 当天看到的第一个权益
    Money peak{};
    void update(std::int64_t now_ns, Money equity);
};

struct Facts {
    Money equity{};
    EquityMarks marks;
    Money maint_margin{};
    // 离强平最近的那个品种。没有持仓或场所不给强平价时是最大值。
    std::int64_t liq_distance = std::numeric_limits<std::int64_t>::max();
    std::uint32_t liq_instrument{};
    std::int64_t unknown_age_ns{}; // 最老的那张 Unknown 订单已经多久
    std::uint32_t unknown_instrument{};
    bool trapped{};
    std::int64_t reconcile_diff{}; // 确认过的持仓差额：交易所 − 本地，数量 raw。0 表示没有
    std::uint32_t diff_instrument{};
    int venue_rejects{}; // 连续被交易所拒了多少次
};

// part ÷ whole，10^-8，向下取整。part 不是正数时是 0；whole 不是正数或结果放不下时是最大值。
std::int64_t ratio(std::int64_t part, std::int64_t whole);

void evaluate(const RealtimeLimits& limits, const Facts& facts, std::vector<Trigger>& out);

} // namespace quant::risk

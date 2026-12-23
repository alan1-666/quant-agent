#pragma once

// 实盘和模拟盘里，一个账户从消息到命令的全部逻辑：重启恢复、收目标、实时风控、对账、下单。
// 下单本身还是 Oms，和回测是同一份；这里是回测用不到的那一圈。
//
// 确定性：时间只取自消息，不起线程、不碰网络。同样的消息序列得到同样的命令和熔断事件，
// 所以 core 的输入日志可以拿来重放。
//
// 用法：trader 的 core 线程建一个 Desk，start 一次，之后每条输入都交给 on，
// 把 out 里的命令按 account_id 发给对应的网关，把 circuits().take_events() 拿去告警。
// 定时靠 Tick，建议每秒几次：超时、重挂、风控都在 Tick 里推进。

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/oms/oms.hpp"
#include "quant/risk/circuit.hpp"
#include "quant/risk/realtime.hpp"

namespace quant::oms {

struct AccountConfig {
    // strategy_id（1 到 65535）、account_id、venue 都在 oms 里。clamp_to_reduce 会被强制打开。
    Config oms;
    std::vector<core::Instrument> instruments;
    risk::RealtimeLimits risk;
    risk::EquityMarks marks; // 上次退出时存下来的；第一次启动就用默认值

    std::int64_t bar_ns = 60'000'000'000;             // 目标晚于收盘这么久就作废
    std::int64_t snapshot_every_ns = 30'000'000'000;  // 定时对账
    std::int64_t snapshot_confirm_ns = 5'000'000'000; // 第一次发现差异后，隔这么久再拉一次确认
    std::int64_t step_timeout_ns = 10'000'000'000;    // 撤单、快照这么久没结果就重来
    std::int64_t cancel_quiet_ns = 2'000'000'000;     // 全部撤单之后，这么久没有新回报才去拉快照
};

enum class Phase : std::uint8_t {
    Reconciling,   // 撤掉全部挂单，等快照。不发任何新单
    WaitingTarget, // 持仓已经按快照建好，等策略的第一个目标。只许减仓
    Active,
};

struct RuntimeCounters {
    std::uint64_t recovery_retries = 0; // 重启恢复里重来了几次
    std::uint64_t late_targets = 0;     // 太晚到，或者等行情等过了期
    std::uint64_t bad_targets = 0;      // 没收齐、顺序不对、数值不合理
    std::uint64_t snapshot_timeouts = 0;
    std::uint64_t bad_snapshots = 0; // 没收齐，或者同一个品种出现两次
    // 连续多少次对账时，有品种因为正在下单而没法比。一直涨说明这个账户长期没有真正对过账，要告警。
    std::uint64_t reconcile_skipped_in_a_row = 0;
};

class AccountRuntime {
public:
    AccountRuntime(AccountConfig config, risk::Circuits& circuits, risk::OrderWindow& venue_orders);

    // 开始重启恢复。可以再调一次：人工确认过持仓差异之后，重新以交易所为准。
    void start(std::int64_t now_ns, std::vector<core::GatewayCmd>& out);
    // 按最新的事实算一遍实时风控，只改熔断状态，不发命令。
    void evaluate(std::int64_t now_ns);
    // 不是给这个账户、这个策略的消息直接忽略。
    void on(const core::Msg& msg, std::vector<core::GatewayCmd>& out);

    Phase phase() const { return phase_; }
    // 估计的权益：上一次快照，加上之后的价格变动和成交的损益。
    Money equity() const { return equity_; }
    const Oms& oms() const { return oms_; }
    const risk::EquityMarks& marks() const { return marks_; } // 要存盘，重启后填回配置
    const RuntimeCounters& counters() const { return counters_; }
    const AccountConfig& config() const { return config_; }

private:
    struct Book {
        core::Instrument info;
        std::int64_t bid = 0, ask = 0, bbo_ns = 0;
        std::int64_t mark = 0, mark_ns = 0;
        std::int64_t snap_position = 0, liq_price = 0; // 上一次快照里的
        std::int64_t last_activity_ns = 0;             // 最近一次发单或收到回报
        std::int64_t suspect_diff = 0;                 // 上一次能比的快照差了多少
        std::int64_t diff = 0;                         // 确认过的差额
        bool ready() const { return bid > 0 && ask > 0 && mark > 0; }
    };
    struct TargetGroup {
        std::int64_t bar_close_ns{};
        std::uint32_t n{};
        bool bad{}; // 已经判定作废，剩下的条目忽略
        std::vector<core::TargetWeight> items;
    };
    struct Snapshot {
        core::AccountState account;
        std::vector<core::PositionState> positions;
    };

    Book* book(std::uint32_t id);
    void advance(std::int64_t ts) { now_ = std::max(now_, ts); }
    void command(core::GatewayCmd::Kind kind, const core::OrderRequest& order,
                 std::vector<core::GatewayCmd>& out);
    void flush(std::vector<core::GatewayCmd>& out);

    void on_bbo(const core::Bbo& m);
    void on_mark(Book& b, std::int64_t mark, std::int64_t ts);
    void push_market(const Book& b);
    void on_exec(const core::Exec& m, std::vector<core::GatewayCmd>& out);
    void on_target(const core::TargetWeight& t);
    void on_snapshot(const Snapshot& s);
    void reconcile();

    void begin_cancel(std::vector<core::GatewayCmd>& out);
    void request_snapshot(std::vector<core::GatewayCmd>& out);
    void recover(std::vector<core::GatewayCmd>& out);
    void apply_target();
    void settle(std::vector<core::GatewayCmd>& out); // 每条会引起动作的消息之后都走一遍

    AccountConfig config_;
    risk::Circuits& circuits_;
    Oms oms_;
    std::vector<Book> books_;
    std::int64_t now_ = 0;

    Phase phase_ = Phase::Reconciling;
    bool started_ = false;
    bool cancelling_ = false;       // Reconciling 分两步：撤单、等快照
    std::int64_t step_ns_ = 0;      // 这一步什么时候开始的
    std::int64_t last_exec_ns_ = 0; // 恢复期间最近一条回报

    std::optional<TargetGroup> assembling_, pending_;
    std::int64_t last_bar_ns_ = 0;

    std::optional<Snapshot> snapshot_;   // 正在收的
    std::int64_t snapshot_asked_ns_ = 0; // 最近一次要快照的时间
    bool snapshot_waiting_ = false;
    std::int64_t next_snapshot_ns_ = 0;

    Money equity_ = 0, maint_margin_ = 0;
    risk::EquityMarks marks_;
    bool trapped_ = false;
    std::int64_t foreign_position_ = 0; // 账户里出现了不归我们管的品种
    std::uint32_t foreign_instrument_ = 0;
    int venue_rejects_ = 0;
    bool venue_down_ = false;
    RuntimeCounters counters_;

    std::vector<Command> cmds_;
    std::vector<risk::Trigger> triggers_;
};

// 一个进程里的全部账户，加上它们共用的熔断状态和场所级频率。
// 运维命令和场所状态只在这里处理一次，再分给各个账户。
class Desk {
public:
    // 账户号、策略号都不能重复：每个策略独占一个账户（决策 D7）。
    explicit Desk(std::vector<AccountConfig> accounts);

    void start(std::int64_t now_ns, std::vector<core::GatewayCmd>& out);
    void on(const core::Msg& msg, std::vector<core::GatewayCmd>& out);

    risk::Circuits& circuits() { return circuits_; }
    const std::vector<std::unique_ptr<AccountRuntime>>& accounts() const { return accounts_; }
    AccountRuntime& account(std::uint32_t account_id); // 没有就抛 std::out_of_range
    // 范围写错的运维命令：没有执行，只计数。admin 收命令时先用 has 查，把错误还给人。
    std::uint64_t bad_admin_cmds() const { return bad_admin_cmds_; }
    bool has(risk::Scope scope, std::uint32_t id) const;

private:
    risk::Circuits circuits_;
    std::unordered_map<core::Venue, std::unique_ptr<risk::OrderWindow>> windows_;
    std::vector<std::unique_ptr<AccountRuntime>> accounts_;
    std::uint64_t bad_admin_cmds_ = 0;
};

} // namespace quant::oms

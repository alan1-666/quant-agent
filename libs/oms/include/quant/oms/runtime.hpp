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
//
// 快照要对得上号：每条 Snapshot 命令的 order.cl_id 是这次请求的编号，网关要把它原样填进
// AccountState 和 PositionState 的 snapshot_id。对不上当前这次请求的快照一律不用，只计数。
// 没有编号就分不清一份快照是哪次请求的回答，超时之后重新要，旧的那份晚到会被当成新的。

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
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
    bool disabled = false;   // 上次退出时是停用的，接着停用
    // 以前的策略在这个账户里留下的零头：小于最小名义价值，交易所不收，平不掉。品种号 → 数量 raw。
    // 本策略不交易的品种里，快照的数量和这里一模一样才放过，差一点都算对账差异。
    std::map<std::uint32_t, std::int64_t> leftovers;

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
    // 太晚到，或者等行情等过了期。没有执行，但会记着：下一组及时的目标到了，或者策略说自己追上了
    // （再来一条 StrategyStatus::Loaded），就按它最后说的补上
    std::uint64_t late_targets = 0;
    std::uint64_t bad_targets = 0; // 没收齐、顺序不对、数值不合理
    std::uint64_t snapshot_timeouts = 0;
    std::uint64_t bad_snapshots = 0; // 没收齐，或者同一个品种出现两次
    // 编号对不上当前请求的快照。偶尔一次是晚到的；每次都涨说明网关没有把编号填回来
    std::uint64_t late_snapshots = 0;
    // 连续多少次对账没有结论：有品种正在下单没法比，或者看到了差异但还没确认。
    // 一直涨说明这个账户长期没有真正对过账，要告警。
    std::uint64_t reconcile_skipped_in_a_row = 0;
};

class AccountRuntime {
public:
    AccountRuntime(AccountConfig config, risk::Circuits& circuits, risk::OrderWindow& venue_orders);

    // 开始重启恢复。可以再调一次：人工确认过持仓差异之后，重新以交易所为准。
    void start(std::int64_t now_ns, std::vector<core::GatewayCmd>& out);
    // 按最新的事实算一遍实时风控，只改熔断状态，不发命令。
    void evaluate(std::int64_t now_ns);
    // 回撤从现在的权益重新算起。只在人恢复了因为回撤锁住的策略时用。
    void reset_peak() { marks_.peak = equity_; }
    // 不是给这个账户、这个策略的消息直接忽略。
    void on(const core::Msg& msg, std::vector<core::GatewayCmd>& out);

    Phase phase() const { return phase_; }
    // 估计的权益：上一次快照，加上之后的价格变动和成交的损益。
    Money equity() const { return equity_; }
    const Oms& oms() const { return oms_; }
    bool disabled() const { return disabled_; }
    // 正在下线，而且已经平干净：没有活着的单，剩下的持仓都小于最小名义价值，交易所不收。
    bool retired() const;
    const risk::EquityMarks& marks() const { return marks_; } // 要存盘，重启后填回配置
    const RuntimeCounters& counters() const { return counters_; }
    const AccountConfig& config() const { return config_; }
    std::int64_t now() const { return now_; } // 最近一条消息的时间

private:
    struct Book {
        core::Instrument info;
        std::int64_t bid = 0, ask = 0, bbo_ns = 0;
        std::int64_t mark = 0, mark_ns = 0;
        std::int64_t snap_position = 0, liq_price = 0; // 上一次快照里的
        bool moved = false;                            // 最近一次要快照之后又收到过成交
        // 快照差了多少，还没确认；从什么时候开始差这么多的。确认过的差额在 Oms::venue_diff
        std::int64_t suspect_diff = 0, suspect_ns = 0;
        bool ready() const { return bid > 0 && ask > 0 && mark > 0; }
    };
    // 这两个每分钟、每次对账都要用，所以不用 optional：清空以后内存留着，下一次不再分配。
    struct TargetGroup {
        bool open = false; // 有没有内容
        std::int64_t bar_close_ns{};
        std::uint32_t n{};
        bool bad{}; // 已经判定作废，剩下的条目忽略
        std::vector<core::TargetWeight> items;
        void start(std::int64_t bar_close, std::uint32_t count) {
            open = true;
            bar_close_ns = bar_close;
            n = count;
            bad = false;
            items.clear();
        }
    };
    struct Snapshot {
        bool open = false;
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
    void miss(const TargetGroup& g);
    void repay(TargetGroup& g);
    void set_offline(bool& flag, bool on); // 停用、下线：平仓，旧目标作废，新目标不收
    void on_snapshot(const Snapshot& s);
    void reconcile();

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
    // Reconciling 里走到哪一步
    enum class Step : std::uint8_t {
        Cancel,   // 还没发撤单：刚开始，或者场所不可用
        Quiet,    // 撤单发了，等安静下来
        Snapshot, // 等快照
    } step_ = Step::Cancel;
    std::int64_t step_ns_ = 0;      // 这一步什么时候开始的
    std::int64_t last_exec_ns_ = 0; // 恢复期间最近一条回报

    TargetGroup assembling_, pending_;       // 正在收的；收齐了、还没执行的
    std::map<std::uint32_t, double> missed_; // 策略说过、还没执行的目标，每个品种只留最后一次
    std::int64_t last_bar_ns_ = 0;

    Snapshot snapshot_;                  // 正在收的
    std::int64_t snapshot_asked_ns_ = 0; // 最近一次要快照的时间，也是这次请求的编号
    bool snapshot_waiting_ = false;
    std::int64_t next_snapshot_ns_ = 0;

    Money equity_ = 0, maint_margin_ = 0;
    risk::EquityMarks marks_;
    bool trapped_ = false;
    bool disabled_ = false;             // 人工停用，可以再启用
    bool retiring_ = false;             // 下线，平完就从 Desk 里去掉
    std::int64_t foreign_position_ = 0; // 账户里出现了不归我们管的品种
    std::uint32_t foreign_instrument_ = 0;
    int venue_rejects_ = 0;
    bool venue_down_ = false;
    RuntimeCounters counters_;

    std::vector<Command> cmds_;
    std::vector<risk::Trigger> triggers_;
};

// 平干净、已经从 Desk 里去掉的策略。
struct Unloaded {
    std::uint32_t strategy_id{}, account_id{};
    std::map<std::uint32_t, std::int64_t> leftovers; // 平不掉、还留在账户里的，下一个账户配置要带上
};

// 一个进程里的全部账户，加上它们共用的熔断状态和场所级频率。
// 运维命令和场所状态只在这里处理一次，再分给各个账户。
class Desk {
public:
    // 账户号、策略号都不能重复：每个策略独占一个账户（决策 D7）。
    explicit Desk(std::vector<AccountConfig> accounts);

    void start(std::int64_t now_ns, std::vector<core::GatewayCmd>& out);
    // 运行中加一个账户，马上开始重启恢复。之前收到的行情和场所状态会先补给它：
    // 否则场所断着的时候加进来，它会以为撤单已经发到了。
    void add(AccountConfig account, std::int64_t now_ns, std::vector<core::GatewayCmd>& out);
    // 收到 StrategyStatus::Unloaded 的策略先平仓，平完自动去掉。这里取走刚去掉的。
    std::vector<Unloaded> take_unloaded() { return std::exchange(unloaded_, {}); }
    void on(const core::Msg& msg, std::vector<core::GatewayCmd>& out);

    risk::Circuits& circuits() { return circuits_; }
    const std::vector<std::unique_ptr<AccountRuntime>>& accounts() const { return accounts_; }
    AccountRuntime& account(std::uint32_t account_id); // 没有就抛 std::out_of_range
    // 范围写错的运维命令：没有执行，只计数。admin 收命令时先用 has 查，把错误还给人。
    std::uint64_t bad_admin_cmds() const { return bad_admin_cmds_; }
    bool has(risk::Scope scope, std::uint32_t id) const;

private:
    AccountRuntime& insert(AccountConfig account);

    risk::Circuits circuits_;
    std::unordered_map<core::Venue, std::unique_ptr<risk::OrderWindow>> windows_;
    std::vector<std::unique_ptr<AccountRuntime>> accounts_;
    std::uint64_t bad_admin_cmds_ = 0;
    std::vector<Unloaded> unloaded_;
    // 每个品种最近一条行情，每个场所和品种最近一条状态。给 add 用
    std::map<std::uint32_t, core::Bbo> last_bbo_;
    std::map<std::uint32_t, core::Funding> last_mark_;
    std::map<std::pair<core::Venue, std::uint32_t>, core::MdStatus> last_status_;
};

} // namespace quant::oms

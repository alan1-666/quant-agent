#pragma once

// 订单管理：把策略的目标仓位变成订单，跟踪订单状态和持仓（架构文档 §5.1）。
//
// 确定性：所有输入都是带时间的函数调用，自己不取时间、不起线程。同样的调用序列得到同样的命令序列。
// 回测、模拟盘、实盘用的是同一份代码，区别只在命令发给谁。
//
// 每个品种同一时刻最多一张活着的订单。
//
// 一个 Oms 对象管一个策略、一个账户（决策 D7）。几个 Oms 之间共用的只有两样，都从构造参数传进来：
// 熔断状态（risk::Circuits）和场所级的下单频率（risk::OrderWindow）。不传就用自己的，回测是这样用的。
// 实盘的对账、重启恢复、实时风控在 runtime.hpp。

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/order.hpp"
#include "quant/core/refdata.hpp"
#include "quant/oms/order_state.hpp"
#include "quant/risk/circuit.hpp"
#include "quant/risk/risk.hpp"

namespace quant::oms {

using core::Money;

enum class Algo : std::uint8_t {
    PassiveThenCross, // 先在买一 / 卖一挂单，定时按新盘口重挂；到截止时间还没完成，剩下的吃单
    Immediate,        // 直接发带保护价的吃单
};

struct Config {
    std::uint32_t start_sec{}; // 进程启动时刻（秒），编订单号用
    // 策略号，编进订单号，同一秒启动的几个 Oms 也不撞号。最大 65535。
    // 0 只给「整个进程只有一个 Oms」的场合用（回测），规则见 oms.cpp 的 next_id。
    std::uint32_t strategy_id{};
    std::uint32_t account_id{};
    core::Venue venue{};
    Money capital{};                   // 这个策略的资金
    std::int64_t leverage_bp = 10'000; // 杠杆上限，万分之一。weight = 1 对应 capital × 杠杆 的名义
    Money rebalance_threshold{};       // 目标和现状差得比这还少就不动（默认取资金的 0.5%）
    Algo algo = Algo::PassiveThenCross;
    std::int64_t requote_ns = 20'000'000'000;   // 挂单这么久没成交就撤掉重挂
    std::int64_t deadline_ns = 120'000'000'000; // 一次执行最多挂这么久，之后吃单
    std::int64_t cross_band = 500'000;          // 吃单的保护价离盘口多远，10^-8（0.005 = 0.5%）
    // 发单或撤单后这么久没回报就去查单；实盘里吃单收到以后这么久没结果，也去查
    std::int64_t report_timeout_ns = 5'000'000'000;
    std::int64_t retry_ns = 60'000'000'000; // 被风控拒绝或吃单没成交后，隔这么久再试
    std::int64_t rate_window_ns = 10'000'000'000;
    // 只许减仓时（熔断，或者行情陈旧）怎么对待一个会加仓的目标。
    //   false：加仓的单被风控拒掉，已经挂着的不管。
    //   true：把目标收到「现在的持仓」和 0 之间：会加仓的挂单撤掉；目标要反手时先平到 0，
    //         而不是因为整张单不算减仓就一动不动。
    // 实盘一律 true（AccountRuntime 里强制）。默认 false 只为了一件事：
    // 已有的回测结果逐字节不变。两者只在触发过只减仓的那段时间里有区别。
    bool clamp_to_reduce = false;
    risk::Limits limits;
};

// 一个品种现在能下什么单（除息前后）。和熔断分开：不报警，不看 clamp_to_reduce。
// 放开以后自己接着做完。
enum class Gate : std::uint8_t {
    Open,
    ReduceOnly, // 交易所只收减仓的：目标收到「现在的持仓」和 0 之间
    Closed,     // 挂着的撤掉，什么都不发。只有熔断平仓不受它管
};

struct Command {
    enum class Kind : std::uint8_t { New, Cancel, Query } kind{};
    core::OrderRequest order; // Cancel / Query 只用到 cl_id 和 instrument_id
};

struct Counters {
    std::uint64_t orders = 0;
    std::uint64_t risk_rejects = 0;
    std::uint64_t venue_rejects = 0;
    std::uint64_t unexpected_reports = 0; // 对不上订单，或者状态机不接受的回报
    std::uint64_t timeouts = 0;           // 回报超时、转去查单的订单数
    std::uint64_t pauses = 0;             // 单个品种连续被事前风控拒，停到目标变了为止的次数
    risk::Verdict last_risk_verdict = risk::Verdict::Ok;
    std::array<std::uint64_t, 16> risk_rejects_by_verdict{}; // 下标是 risk::Verdict 的值
};

class Oms {
public:
    // circuits 和 venue_orders 是几个 Oms 共用的，要活得比 Oms 长。空就用自己的。
    Oms(std::span<const core::Instrument> instruments, Config config,
        risk::Circuits* circuits = nullptr, risk::OrderWindow* venue_orders = nullptr);

    // 行情：买一、卖一、标记价格。
    void on_market(std::uint32_t instrument_id, std::int64_t bid, std::int64_t ask,
                   std::int64_t mark, std::int64_t ts_ns);
    // 行情源报的状态。instrument_id = 0 是整个场所，和单个品种的分开记，取更糟的那个：
    // 单个品种陈旧，要等这个品种自己报恢复。
    void on_md_status(std::uint32_t instrument_id, core::MdStatus::State state);
    void set_gate(std::uint32_t instrument_id, Gate gate);
    // 账户权益，用来查杠杆。
    void on_equity(Money equity) { equity_ = equity; }

    // 策略给出新的目标仓位比例（[-1, 1]）。
    void on_target(std::uint32_t instrument_id, double weight, std::int64_t now_ns,
                   std::vector<Command>& out);
    // 交易所（或成交模型）的回报。
    void on_report(const core::ExecReport& report, std::int64_t now_ns, std::vector<Command>& out);
    // 查单结果：交易所没有这张单。
    void on_not_found(std::uint64_t cl_id, std::int64_t now_ns, std::vector<Command>& out);
    // 品种下线，持仓已经由交易所强制结算：忘掉它的挂单、持仓、目标和行情。
    // 行情再来之前，给它的目标都不生效。
    void on_closed_out(std::uint32_t instrument_id);
    // 定时。实盘每秒若干次，回测每分钟一次。
    void on_timer(std::int64_t now_ns, std::vector<Command>& out);

    // 重启恢复：以交易所的持仓为准，忘掉本地的订单和目标。行情留着。
    void adopt(std::uint32_t instrument_id, std::int64_t position);
    // 对账确认的差额：交易所 − 本地，0 表示对得上。不改持仓，只影响之后怎么下单：
    // 平仓平的是交易所那边的数量，按本地错的数量平会在交易所开出反向的仓位。
    void set_venue_diff(std::uint32_t instrument_id, std::int64_t diff);

    // 人工切策略这一级的熔断。只能变严；恢复用 resume。Halted 及以上会撤掉所有挂单，
    // Flatten 还会平仓。共用 Circuits 时，别处引起的变化在下一次定时生效。
    void escalate(risk::CircuitState state, std::int64_t now_ns, std::vector<Command>& out);
    // 只恢复策略这一级，别的级还没恢复的话 state() 不会变。
    void resume(std::int64_t now_ns = 0) {
        circuits().resume(risk::Scope::Strategy, config_.strategy_id, now_ns);
    }

    // 四级合起来的熔断状态。
    risk::CircuitState state() const {
        return circuits().effective(config_.venue, config_.account_id, config_.strategy_id);
    }
    std::int64_t position(std::uint32_t instrument_id) const;
    std::int64_t venue_diff(std::uint32_t instrument_id) const;
    // 交易所那边的持仓：本地持仓加上确认过的差额。没有差异时就是 position。
    std::int64_t venue_position(std::uint32_t instrument_id) const {
        return position(instrument_id) + venue_diff(instrument_id);
    }
    // 当前持仓占「资金 × 杠杆」的比例，交给策略的 position_weight。
    double position_weight(std::uint32_t instrument_id) const;
    std::optional<State> live_order_state(std::uint32_t instrument_id) const;
    // 最老的那张 Unknown 订单：品种和已经多久。没有就是 {0, 0}。场所不可用的时间不算在内。
    struct Unknown {
        std::uint32_t instrument_id{};
        std::int64_t age_ns{};
    };
    Unknown oldest_unknown(std::int64_t now_ns) const;
    const Counters& counters() const { return counters_; }

private:
    struct Live {
        core::OrderRequest order;
        State state = State::PendingNew;
        bool sliced = false; // 按单笔上限切小过
        std::int64_t filled = 0;
        std::int64_t placed_ns = 0;
        std::int64_t last_event_ns = 0; // 上一次我们发命令或收到回报的时间，用来判断超时
        std::int64_t unknown_ns = 0;    // 什么时候变成 Unknown 的
    };
    struct Leg {
        core::Instrument info;
        std::int64_t bid = 0, ask = 0, mark = 0, market_ts_ns = 0;
        std::int64_t position = 0;
        std::int64_t venue_diff = 0; // 见 set_venue_diff
        std::int64_t target_qty = 0;
        bool has_target = false;
        bool executing = false;       // 正在为当前目标下单
        std::int64_t deadline_ns = 0; // 这次执行的截止时间
        std::int64_t next_try_ns = 0; // 在这之前不发新单
        bool flattening = false;      // 这次熔断平仓的目标已经设好了
        int rejects = 0;              // 连续被事前风控拒了几次
        int venue_rejects = 0;        // 连续被交易所拒了几次，越多歇得越久
        bool paused = false;          // 被拒太多次，等目标数量变了再试
        core::MdStatus::State md{};
        Gate gate{};
        std::optional<Live> live;
    };

    Leg* leg(std::uint32_t id);
    const Leg* leg(std::uint32_t id) const;
    void pump(Leg& l, std::int64_t now_ns, std::vector<Command>& out);
    void cancel(Leg& l, std::int64_t now_ns, std::vector<Command>& out);
    void apply(Leg& l, Event e, std::int64_t now_ns, std::vector<Command>& out);
    Money gross_except(const Leg& skip) const;
    std::uint64_t next_id();
    // 交易进程里才是真的。吃单在途时怎么办，只改了实盘这一边：回测照老规矩走，
    // 已有的回测结果逐字节不变（同 clamp_to_reduce）。
    bool live() const { return venue_orders_ != nullptr; }
    core::MdStatus::State md_state(const Leg& l) const { return std::max(l.md, venue_md_); }
    risk::Circuits& circuits() { return shared_circuits_ ? *shared_circuits_ : own_circuits_; }
    const risk::Circuits& circuits() const {
        return shared_circuits_ ? *shared_circuits_ : own_circuits_;
    }

    Config config_;
    std::vector<Leg> legs_;
    risk::Circuits own_circuits_;
    risk::Circuits* shared_circuits_;
    risk::OrderWindow own_orders_;
    risk::OrderWindow* venue_orders_; // 空表示场所上只有自己，只有回测这样
    core::MdStatus::State venue_md_{};
    Money equity_ = 0;
    std::uint32_t seq_ = 0;
    Counters counters_;
};

} // namespace quant::oms

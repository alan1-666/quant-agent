#pragma once

// 订单管理：把策略的目标仓位变成订单，跟踪订单状态和持仓（架构文档 §5.1）。
//
// 确定性：所有输入都是带时间的函数调用，自己不取时间、不起线程。同样的调用序列得到同样的命令序列。
// 回测、模拟盘、实盘用的是同一份代码，区别只在命令发给谁。
//
// 每个品种同一时刻最多一张活着的订单。
//
// ponytail: 一个 Oms 对象管一个策略、一家交易所。频率限制的「策略级」和「交易所级」
// 现在数的是同一批订单；多策略共用一家交易所时，交易所级的计数要提到上一层。

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

#include "quant/core/order.hpp"
#include "quant/core/refdata.hpp"
#include "quant/oms/order_state.hpp"
#include "quant/risk/risk.hpp"

namespace quant::oms {

using core::Money;

enum class Algo : std::uint8_t {
    PassiveThenCross, // 先在买一 / 卖一挂单，定时按新盘口重挂；到截止时间还没完成，剩下的吃单
    Immediate,        // 直接发带保护价的吃单
};

struct Config {
    std::uint32_t
        start_sec{}; // 进程启动时刻（秒）。订单号 = start_sec << 32 | 自增序号，重启不会撞号
    Money capital{}; // 这个策略的资金
    std::int64_t leverage_bp = 10'000; // 杠杆上限，万分之一。weight = 1 对应 capital × 杠杆 的名义
    Money rebalance_threshold{};       // 目标和现状差得比这还少就不动（默认取资金的 0.5%）
    Algo algo = Algo::PassiveThenCross;
    std::int64_t requote_ns = 20'000'000'000;       // 挂单这么久没成交就撤掉重挂
    std::int64_t deadline_ns = 120'000'000'000;     // 一次执行最多挂这么久，之后吃单
    std::int64_t cross_band = 500'000;              // 吃单的保护价离盘口多远，10^-8（0.005 = 0.5%）
    std::int64_t report_timeout_ns = 5'000'000'000; // 发单或撤单后这么久没回报就去查单
    std::int64_t retry_ns = 60'000'000'000;         // 被风控拒绝或吃单没成交后，隔这么久再试
    std::int64_t rate_window_ns = 10'000'000'000;
    risk::Limits limits;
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
    std::uint64_t timeouts = 0;
    risk::Verdict last_risk_verdict = risk::Verdict::Ok;
    std::array<std::uint64_t, 16> risk_rejects_by_verdict{}; // 下标是 risk::Verdict 的值
};

class Oms {
public:
    Oms(std::span<const core::Instrument> instruments, Config config);

    // 行情：买一、卖一、标记价格。
    void on_market(std::uint32_t instrument_id, std::int64_t bid, std::int64_t ask,
                   std::int64_t mark, std::int64_t ts_ns);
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

    // 切熔断状态。只能变严；恢复用 resume（人工）。Halted 及以上会撤掉所有挂单，Flatten 还会平仓。
    void escalate(risk::CircuitState state, std::int64_t now_ns, std::vector<Command>& out);
    void resume() {
        state_ = risk::CircuitState::Active;
        consecutive_rejects_ = 0;
    }

    risk::CircuitState state() const { return state_; }
    std::int64_t position(std::uint32_t instrument_id) const;
    // 当前持仓占「资金 × 杠杆」的比例，交给策略的 position_weight。
    double position_weight(std::uint32_t instrument_id) const;
    std::optional<State> live_order_state(std::uint32_t instrument_id) const;
    const Counters& counters() const { return counters_; }

private:
    struct Live {
        core::OrderRequest order;
        State state = State::PendingNew;
        std::int64_t filled = 0;
        std::int64_t placed_ns = 0;
        std::int64_t last_event_ns = 0; // 上一次我们发命令或收到回报的时间，用来判断超时
    };
    struct Leg {
        core::Instrument info;
        std::int64_t bid = 0, ask = 0, mark = 0, market_ts_ns = 0;
        std::int64_t position = 0;
        std::int64_t target_qty = 0;
        bool has_target = false;
        bool executing = false;       // 正在为当前目标下单
        std::int64_t deadline_ns = 0; // 这次执行的截止时间
        std::int64_t next_try_ns = 0; // 在这之前不发新单
        std::optional<Live> live;
    };

    Leg* leg(std::uint32_t id);
    const Leg* leg(std::uint32_t id) const;
    void pump(Leg& l, std::int64_t now_ns, std::vector<Command>& out);
    void cancel(Leg& l, std::int64_t now_ns, std::vector<Command>& out);
    void apply(Leg& l, Event e, std::int64_t now_ns, std::vector<Command>& out);
    Money gross_except(const Leg& skip) const;

    Config config_;
    std::vector<Leg> legs_;
    risk::CircuitState state_ = risk::CircuitState::Active;
    Money equity_ = 0;
    std::uint32_t seq_ = 0;
    int consecutive_rejects_ = 0;
    std::deque<std::int64_t> recent_orders_; // 窗口内发出的订单时间
    Counters counters_;
};

} // namespace quant::oms

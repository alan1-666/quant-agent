#pragma once

// 成交模型：回测里代替交易所。只看 1 分钟 K 线，规则故意偏保守（架构文档 §7.2）。
//
//   主动单（Ioc）  在提交之后的第一根 K 线的开盘价成交，价格再往不利方向加滑点，收吃单费。
//                  加完滑点比保护价还差，就不成交，订单撤销。
//   挂单（PostOnly）价格被「穿过」才成交：买单要求这根 K 线的 low 严格小于挂单价，
//                  卖单要求 high 严格大于挂单价。按挂单价成交，收挂单费。
//                  提交时如果会立刻成交（买价 >= 估计的卖一），直接拒绝。
//   资金费         调用方在结算时刻传入费率和标记价格，按当时的持仓计：费率为正，多头付、空头收。
//
// 不看未来：一张订单只会被开始时间不早于它提交时间的 K 线撮合。
// 全部用整数算。同样的输入顺序，结果逐位相同。
//
// ponytail: 不模拟盘口深度和排队位置，订单总是一次全部成交。资金量大到会吃穿盘口、
// 或者做盘口级策略时，要换成用 bookTicker / L2 数据的模型。

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "quant/core/order.hpp"
#include "quant/core/refdata.hpp"

namespace quant::sim {

using core::Money;

struct Bar {
    std::int64_t open_time_ns{};
    std::int64_t open{}, high{}, low{}, close{}; // 价格 raw
};

struct Bbo {
    std::int64_t bid{}, ask{};
};

struct Config {
    Money initial_cash{};
    // 手续费和滑点的倍数，单位万分之一：10000 就是 1 倍。用来做「成本翻倍还赚不赚」的压力测试。
    std::int64_t fee_mult_bp = 10'000;
    std::int64_t slip_mult_bp = 10'000;
};

class Sim {
public:
    Sim(std::span<const core::Instrument> instruments, Config config);

    // 提交订单。回报追加到 out：New 或 Rejected。
    void submit(const core::OrderRequest& order, std::int64_t now_ns,
                std::vector<core::ExecReport>& out);

    // 撤单。回报：Canceled，或者 Rejected(UnknownOrder)。
    void cancel(std::uint64_t cl_id, std::int64_t now_ns, std::vector<core::ExecReport>& out);

    // 一根 1 分钟 K 线。成交回报的时间：主动单是这根 K 线的开始，挂单是这根 K 线的结束。
    void on_bar(std::uint32_t instrument_id, const Bar& bar, std::vector<core::ExecReport>& out);

    // 资金费结算。返回这次付出的金额（负数是收到）。
    Money on_funding(std::uint32_t instrument_id, std::int64_t rate, std::int64_t mark_price);

    // 估计的盘口：最近一根 K 线的 close ± half_spread_ticks 个 tick。还没有 K 线时返回 {0, 0}。
    Bbo bbo(std::uint32_t instrument_id) const;

    // ---- 账本 ----
    std::int64_t position(std::uint32_t instrument_id) const; // 数量 raw，带符号
    Money cash() const { return cash_; } // 初始资金 + 所有成交的现金流 − 手续费 − 资金费
    Money equity() const;                // 现金 + 持仓按最近收盘价计的价值
    Money fees_paid() const { return fees_; }
    Money funding_paid() const { return funding_; }
    std::size_t open_orders() const { return orders_.size(); }

private:
    struct Book {
        core::Instrument info;
        std::int64_t position = 0;
        std::int64_t last_close = 0;
    };
    struct Resting {
        core::OrderRequest order;
        std::int64_t submit_ns;
    };

    Book* book(std::uint32_t id);
    const Book* book(std::uint32_t id) const;
    void fill(Book& b, const core::OrderRequest& o, std::int64_t price, bool maker, std::int64_t ts,
              std::vector<core::ExecReport>& out);

    Config config_;
    std::vector<Book> books_;
    std::vector<Resting> orders_; // 按提交顺序，撮合也按这个顺序
    Money cash_, fees_ = 0, funding_ = 0;
};

} // namespace quant::sim

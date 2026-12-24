#pragma once

// 成交模型：回测和模拟盘里代替交易所。规则故意偏保守（架构文档 §7.2）。
// 回测只看 1 分钟 K 线（on_bar），模拟盘看实时盘口（on_quote）。
// 下单检查、手续费、池子公式、账本是同一份。
//
//   主动单（Ioc）  在提交之后的第一根 K 线的开盘价成交，价格再往不利方向加滑点，收吃单费。
//                  加完滑点比保护价还差，就不成交，订单撤销。
//   挂单（PostOnly）价格被「穿过」才成交：买单要求这根 K 线的 low 严格小于挂单价，
//                  卖单要求 high 严格大于挂单价。按挂单价成交，收挂单费。
//                  提交时如果会立刻成交（买价 >= 估计的卖一），直接拒绝。
//
// 现货是 Uniswap v3 的池子，规则不同（架构文档 §16.4，讲解 docs/notes/amm.md）：
//   只有主动单。按上一分钟收盘时的价格和流动性，用合约的公式精确算出成交均价；
//   手续费是池子的费率，另外每笔付 gas。
//   下单时就查：单笔冲击超过上限、买入超过现金、卖出超过持仓，都直接拒绝。
//   这一分钟内最不利的价格越过了保护价，算交易回滚：没有成交，gas 照付，回报是 Canceled。
//
// 用实时盘口时只有「什么时候成交」不同：
//   主动单  有盘口就马上按对手价成交，加滑点和保护价的规则不变。
//   挂单    对手价越过挂单价才成交：买单要求卖一严格小于挂单价。只是碰到不算。
//   池子    按当时的池内价格和最近一根线的流动性成交，价格越过保护价就回滚。
//
//   资金费         调用方在结算时刻传入费率和标记价格，按当时的持仓计：费率为正，多头付、空头收。
//
// 不看未来：一张订单只会被开始时间不早于它提交时间的 K 线撮合。
// 全部用整数算。同样的输入顺序，结果逐位相同。
//
// ponytail: 不模拟盘口深度和排队位置，订单总是一次全部成交。资金量大到会吃穿盘口、
// 或者做盘口级策略时，要换成用 bookTicker / L2 数据的模型。

#include <cstddef>
#include <cstdint>
#include <optional>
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
    // 下面两个只有池子有
    double liquidity{};             // 收盘时的区间内流动性，合约的单位
    std::int64_t gas_price_wei = 0; // 这一分钟的 gas 价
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
    // 结算消息晚到时用：按结算那一刻的持仓计，不是现在的。
    Money on_funding(std::uint32_t instrument_id, std::int64_t rate, std::int64_t mark_price,
                     std::int64_t position);

    // 品种下线：撤掉它的挂单（不发回报），持仓按最近收盘价加滑点、付吃单手续费全部平掉。
    // 有持仓时回报里有一笔 Filled，订单号是 0。交易所下架永续也是这样强制结算的。
    void close_out(std::uint32_t instrument_id, std::int64_t now_ns,
                   std::vector<core::ExecReport>& out);

    // ---- 实时盘口（模拟盘） ----
    // 一条新盘口：先记下，再撮合这个品种的全部挂单和还没成交的主动单。
    // 刚 submit 过也要拿现有的盘口调一次，主动单才会马上成交。
    void on_quote(std::uint32_t instrument_id, Bbo quote, std::int64_t now_ns,
                  std::vector<core::ExecReport>& out);
    // 永续的标记价格，算权益用。
    void set_mark(std::uint32_t instrument_id, std::int64_t mark);
    // 池子最近一根线的流动性和 gas 价。
    void set_pool(std::uint32_t instrument_id, double liquidity, std::int64_t gas_price_wei);
    // 从存盘接着用。
    struct Holding {
        std::uint32_t instrument_id{};
        std::int64_t position{};
        std::int64_t mark{};
    };
    void restore(Money cash, Money fees, Money funding, std::span<const Holding> holdings);

    // 盘口：有实时的就是实时的；否则按最近一根 K 线的 close ± half_spread_ticks 个 tick 估计。
    // 都没有时返回 {0, 0}。
    Bbo bbo(std::uint32_t instrument_id) const;

    // ---- 账本 ----
    std::int64_t position(std::uint32_t instrument_id) const; // 数量 raw，带符号
    Money cash() const { return cash_; } // 初始资金 + 所有成交的现金流 − 手续费 − 资金费
    Money equity() const;                // 现金 + 持仓按最近收盘价（模拟盘是标记价格）计的价值
    std::int64_t mark(std::uint32_t instrument_id) const; // equity 用的那个价格，没有就是 0
    Money fees_paid() const { return fees_; }
    Money funding_paid() const { return funding_; }
    std::size_t open_orders() const { return orders_.size(); }
    // 只和池子有关。gas 已经算在 fees_paid 里，这里单独再列一份。
    Money gas_paid() const { return gas_; }
    std::uint64_t reverts() const { return reverts_; }
    std::uint64_t impact_rejects() const { return impact_rejects_; }

private:
    struct Book {
        core::Instrument info;
        std::int64_t position = 0;
        std::int64_t last_close = 0;
        double last_liquidity = 0;
        std::int64_t last_gas = 0; // 只有模拟盘的池子用
        Bbo quote{};               // 实时盘口，回测里一直是空的
    };
    struct Resting {
        core::OrderRequest order;
        std::int64_t submit_ns;
    };

    Book* book(std::uint32_t id);
    const Book* book(std::uint32_t id) const;
    // 在池子里兑换：现金的变动（买入为负）、成交均价、价格被推了多远。流动性不够时返回空。
    struct PoolSwap {
        Money cash{};
        std::int64_t price{};
        bool too_far{};
    };
    std::optional<PoolSwap> pool_quote(const Book& b, const core::OrderRequest& o) const;
    void swap(Book& b, const core::OrderRequest& o, const Bar& bar,
              std::vector<core::ExecReport>& out);
    // 价格往不利方向加滑点。
    std::int64_t slipped(const Book& b, std::int64_t price, bool buy) const;
    void fill(Book& b, const core::OrderRequest& o, std::int64_t price, bool maker, std::int64_t ts,
              std::vector<core::ExecReport>& out);

    Config config_;
    std::vector<Book> books_;
    std::vector<Resting> orders_; // 按提交顺序，撮合也按这个顺序
    Money cash_, fees_ = 0, funding_ = 0, gas_ = 0;
    std::uint64_t reverts_ = 0, impact_rejects_ = 0;
};

} // namespace quant::sim

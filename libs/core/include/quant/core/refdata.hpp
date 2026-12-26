#pragma once

// 品种信息：每个品种的精度、交易规则和费率。回测、模拟盘、实盘读同一份 refdata.json。

#include <cstdint>
#include <string>
#include <vector>

#include "quant/core/fixed.hpp"

namespace quant::core {

enum class Kind : std::uint8_t {
    Perp, // 永续：可以做空、可以加杠杆，按数据里的记录结算资金费
    Spot, // 现货：仓位不能为负，没有资金费
};

// 现货目前只有一种：Uniswap v3 的池子。
// ponytail: 假设品种的基础币是池子的 token0，而且就是付 gas 的币（WETH）。
// 接别的池子（基础币是 token1，或者不是 ETH）时，这里要加方向和 ETH 的价格来源。
struct Pool {
    int base_decimals{};       // 基础币在链上的小数位，WETH 是 18
    int quote_decimals{};      // 计价币在链上的小数位，USDC 是 6
    std::int64_t gas_units{};  // 一笔交易按多少 gas 算
    std::int64_t max_impact{}; // 单笔最多把池内价格推多远，10^-8。超过就拒单
};

// 在名单里的一段时间，左闭右开。JSON 里 end 写 null 是一直有效，读进来是 INT64_MAX。
struct Member {
    std::int64_t start_ns{}, end_ns{};
};

// 正股的一次分红或拆股，落到某个合约上。
struct CorpAction {
    enum class Kind : std::uint8_t { Dividend, Split } kind{};
    std::string ex_date; // 除息日或拆股日，报错时说是哪一件
    // 同一件事会改几次，比如先有预估的金额，后有确定的。从 known_ns 起才能知道这一版。
    struct Version {
        std::int64_t known_ns{};
        Money amount{};                          // 分红：每一份合约多少，合约的计价单位
        std::int64_t shares_new{}, shares_old{}; // 拆股：一拆八是 8 和 1，八合一是 1 和 8
    };
    std::int64_t
        reduce_only_ns{};        // 交易所从这一刻起只收减仓的单，到 resume_ns 为止。0 是没有这一段
    std::int64_t effective_ns{}; // 分红在这一刻结算，拆股在这一刻停盘
    std::int64_t resume_ns{};    // 恢复交易。拆股从这一刻起是新的价格
    std::vector<Version> versions; // 按写进表里的先后，以后面的为准

    // 到 at 为止知道的最后一版，还不知道有这件事返回空。
    const Version* known(std::int64_t at) const;
    // 从哪一刻起，成交价是新的。
    std::int64_t price_ns() const { return kind == Kind::Split ? resume_ns : effective_ns; }
};

struct Instrument {
    std::uint32_t id{};
    std::string venue; // 场所，也是数据目录的名字：binance_um、hyperliquid、uniswap_v3_arb
    std::string symbol;
    Kind kind{};
    int price_exp{};          // 价格的小数位
    int qty_exp{};            // 数量的小数位
    std::int64_t tick{};      // 最小价格变动（价格 raw）
    std::int64_t lot{};       // 最小下单量，也是数量步长（数量 raw）
    Money min_notional{};     // 最小名义价值
    std::int64_t maker_fee{}; // 挂单费率，10^-8。可以是负数（返佣）
    std::int64_t taker_fee{}; // 吃单费率，10^-8
    std::int64_t slippage{};  // 主动单的滑点，10^-8（0.0002 = 2 个基点）。按品种的流动性分档
    std::int64_t half_spread_ticks{
        1};    // 只有 K 线时估计盘口：买一 = close − 这么多个 tick，卖一 = close + 这么多个
    Pool pool; // 只有现货用
    std::string price_from; // 价格不是这个场所自己的时，写真正的来源，回测结果里会标出来。平时为空
    // 按成交额进出名单的品种，哪几段时间在名单里，从早到晚。空的就是一直在。只对声明了成员会变的策略
    // 起作用，这个判断在 apps/backtest/strategy_host
    std::vector<Member> members;
    // 下面三个只有股票合约有，来自 refdata.json 旁边的 corp_actions.json（research.events.actions
    // 导出）
    std::string market;              // 正股在哪个市场，比如 EQUITY。空的就不是股票合约
    std::vector<CorpAction> actions; // 按 price_ns 从早到晚
    std::int64_t actions_until_ns{}; // 查到哪一刻为止，再往后有没有分红不知道。0 是没有那份文件

    // 交易所在 at 这一刻是不是因为分红只收减仓的单。
    bool reduce_only_at(std::int64_t at) const;
    // at 起（含）最早在名单里的时刻。at 就在名单里返回 at，以后都不在返回 INT64_MAX。
    std::int64_t next_listed(std::int64_t at) const;
};

// 检查一个品种的各项是否自洽，不自洽抛 std::invalid_argument，信息里带 symbol。
void validate(const Instrument& instrument);

// 读 refdata.json。数值字段在 JSON 里都是十进制字符串（"0.1"），不经过浮点。格式见
// docs/notes/sim.md。
std::vector<Instrument> load_refdata(const std::string& path);

} // namespace quant::core

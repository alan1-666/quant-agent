#pragma once

// 回测：单进程、单线程、确定性。把真实的策略模块、订单管理、风控和成交模型接在一起，
// 用历史的 1 分钟线一根一根往前推。除了「交易所」换成成交模型、时间来自数据，其他都是实盘的代码。

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "metrics.hpp"
#include "quant/core/fixed.hpp"
#include "quant/core/order.hpp"
#include "quant/oms/oms.hpp"

namespace quant::backtest {

using core::Money;

struct Params {
    std::filesystem::path strategy; // .wasm
    std::filesystem::path data;     // 列文件的根目录，下面是 <场所>/<品种>/bars，永续还有 funding
    std::filesystem::path refdata;  // refdata.json
    std::int64_t from_ns = 0;       // 含
    std::int64_t to_ns = INT64_MAX; // 不含
    Money capital = 10'000 * core::kMoneyOne;
    std::int64_t leverage_bp = 10'000;
    std::int64_t fee_mult_bp = 10'000;
    std::int64_t slip_mult_bp = 10'000;
    oms::Algo algo = oms::Algo::PassiveThenCross;
    std::filesystem::path input_log; // 不空就顺便写一份策略输入日志，策略编号记 0
};

struct Fill {
    std::int64_t ts_ns{};
    std::uint32_t instrument_id{};
    core::Side side{};
    bool is_maker{};
    std::int64_t price{}, qty{};
    Money fee{};
};

// 策略给出的目标仓位，只在变化时记一条。
struct TargetChange {
    std::int64_t ts_ns{}; // 策略看到的那根线收盘的时刻
    std::uint32_t instrument_id{};
    double weight{};
};

// 一只股票合约在这段时间里的分红和拆股。
struct CorpCount {
    std::size_t dividends{}; // 表里有几次分红
    std::size_t settled{};   // 交易所实际结了几次，比上面少就是漏结，多就是错结
    Money cash{};            // 这些结算一共拿到多少，做空是负的。已经算在 funding 里（符号相反）
    std::size_t splits{};
    std::size_t close_outs{}; // 停盘时还没平完、按最后的价格强制平掉的次数
};

struct Result {
    Metrics metrics;
    std::int64_t first_ns{}, last_ns{}; // 实际跑到的时间范围：第一根线的开始、最后一根线的结束
    std::size_t bars{};
    Money initial{}, final_equity{};
    Money fees{}, funding{};
    Money traded_notional{};    // 所有成交的名义价值之和
    double turnover_per_year{}; // 成交名义 ÷ 初始资金 ÷ 年数
    std::size_t maker_fills{}, taker_fills{};
    std::uint64_t orders{}, risk_rejects{}, venue_rejects{};
    std::map<std::string, std::string> price_proxy; // 品种 → 价格的真正来源。空表示都是自己的价格
    // 品种 → 这段时间里缺了几分钟的数据。空表示都不缺。
    std::map<std::string, std::size_t> missing_minutes;
    bool rolling{};           // 成员会变：范围是各品种时间段的并集，品种中途上线、下线
    std::size_t close_outs{}; // 下线时强制平掉了几次持仓
    std::map<std::string, CorpCount> corp_actions; // 用到的股票合约，一只一条
    bool pool{};                                   // 是不是在池子里交易。是的话下面三个有意义
    Money gas{};                                   // 已经算在 fees 里
    std::uint64_t reverts{}, impact_rejects{};
    std::vector<std::pair<std::string, std::uint64_t>> reject_reasons; // 风控拒绝的原因和次数
    bool ended_active{};                                               // 结束时策略是否还在正常状态
    std::vector<std::int64_t> times_ns;                                // 每分钟一个点
    std::vector<Money> equity;
    std::vector<Fill> fills;
    std::vector<TargetChange> targets;
};

// 出错抛异常：数据或品种信息有问题是 std::runtime_error / std::invalid_argument，
// 策略模块有问题是 wasm::LoadError / wasm::StrategyError。
Result run(const Params& params);

// 把结果写到目录里：result.json、equity/（列文件）、fills/、targets/（列文件）。
void write(const Result& result, const Params& params, const std::filesystem::path& out_dir);

} // namespace quant::backtest

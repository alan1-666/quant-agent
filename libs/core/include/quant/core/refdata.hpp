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
        1}; // 只有 K 线时估计盘口：买一 = close − 这么多个 tick，卖一 = close + 这么多个
};

// 检查一个品种的各项是否自洽，不自洽抛 std::invalid_argument，信息里带 symbol。
void validate(const Instrument& instrument);

// 读 refdata.json。数值字段在 JSON 里都是十进制字符串（"0.1"），不经过浮点。格式见
// docs/notes/sim.md。
std::vector<Instrument> load_refdata(const std::string& path);

} // namespace quant::core

#pragma once

// 练习项 X4：用 nlohmann/json 写的行情解析，和线上用的 simdjson 版本逐字段等价，只给对比用。
// 检查的内容、四舍五入、抛的异常类型都照着 libs/venues 里的写，差别只在用哪个库取字段。

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/venues/binance/parser.hpp"
#include "quant/venues/hyperliquid/parse.hpp"

namespace quant::mdbench {

class NlohmannBinance {
public:
    explicit NlohmannBinance(std::span<const core::Instrument> instruments);
    bool parse(std::string_view frame, std::int64_t recv_ts, core::Msg& out) const;

private:
    venues::binance::Symbols symbols_;
};

class NlohmannHyperliquid {
public:
    explicit NlohmannHyperliquid(std::vector<core::Instrument> instruments);
    venues::hyperliquid::MarketFrame parse(std::int64_t recv_ts, std::string_view frame) const;

private:
    std::vector<core::Instrument> instruments_;
};

} // namespace quant::mdbench

// Uniswap 行情解析的 fuzz：节点的响应 → Feed。
// 输入第一行是 K 线的起点（纳秒），后面每行是一份响应，按顺序喂。
// 坏内容只许报 NodeError；给出来的行情价格必须为正、K 线必须连续、最高最低价要包住开盘收盘。
// 语料由 uniswap_v3_test 的 DISABLED_WriteFuzzCorpus 生成。
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;

namespace {

constexpr std::int64_t kMinute = 60'000'000'000;

void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "不变量不成立：%s\n", what);
        std::abort();
    }
}

core::Instrument weth_usdc() {
    core::Instrument i;
    i.id = 3;
    i.venue = "uniswap_v3_arb";
    i.symbol = "WETHUSDC_500";
    i.kind = core::Kind::Spot;
    i.price_exp = i.qty_exp = 4;
    i.tick = i.lot = 1;
    i.min_notional = core::kMoneyOne;
    i.taker_fee = 50'000;
    i.pool = {
        .base_decimals = 18, .quote_decimals = 6, .gas_units = 200'000, .max_impact = 500'000};
    return i;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::string_view rest(reinterpret_cast<const char*>(data), size);
    const auto line = [&] {
        const std::size_t end = rest.find('\n');
        const std::string_view out = rest.substr(0, end);
        rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
        return out;
    };
    // 起点不是要测的东西，读不出来就换个固定的
    std::int64_t from = 0;
    for (char c : line().substr(0, 18))
        from = from * 10 + (c >= '0' && c <= '9' ? c - '0' : 0);
    from = from < kMinute ? 1'800'000'000'000'000'000 : from / kMinute * kMinute;

    Feed feed({.instrument = weth_usdc(),
               .pool = "0xC6962004f452bE9203591991D15f6b388e09E8D0",
               .bars_from_ns = from,
               .confirmations = 4,
               .log_chunk = 1'000});
    std::vector<core::Msg> out;
    std::int64_t next = from;
    while (!rest.empty()) {
        out.clear();
        try {
            feed.on_frame(1'900'000'000'000'000'000, line(), out);
        } catch (const NodeError&) {
        }
        for (const core::Msg& m : out) {
            if (const auto* b = std::get_if<core::Bbo>(&m)) {
                require(b->bid > 0 && b->ask == b->bid, "盘口价格");
            } else if (const auto* k = std::get_if<core::Kline>(&m)) {
                require(k->low > 0 && k->low <= k->open && k->low <= k->close &&
                            k->high >= k->open && k->high >= k->close,
                        "K 线价格");
                require(k->volume >= 0 && k->gas_price_wei >= 0, "K 线的量和 gas 价");
                require(k->open_time_ns == next, "K 线连续");
                next += kMinute;
            } else {
                require(false, "只该有这两种消息");
            }
        }
        (void)feed.request(); // 不管吃进什么，都要能说出下一步问什么
        (void)feed.busy();
    }
    return 0;
}

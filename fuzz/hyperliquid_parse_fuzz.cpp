// Hyperliquid 的帧和 REST 正文：随便什么输入，只许抛 ParseError，不许崩，不许放出不合理的价格。
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <variant>

#include "quant/venues/hyperliquid/parse.hpp"

using namespace quant;
using namespace quant::venues::hyperliquid;

namespace {

void check(bool ok) {
    if (!ok)
        std::abort();
}
template <class F> void attempt(F f) {
    try {
        f();
    } catch (const ParseError&) {
    }
}
core::Instrument instrument(std::uint32_t id, const char* symbol, int decimals) {
    core::Instrument i;
    i.id = id;
    i.symbol = symbol;
    i.qty_exp = decimals;
    i.price_exp = kPerpPriceDecimals - decimals;
    return i;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const core::Instrument btc = instrument(4, "BTC", 5);
    static MarketParser market({btc, instrument(5, "ETH", 4)});
    static AccountParser account;
    static const Universe universe{{"BTC", {.asset = 0, .sz_decimals = 5}},
                                   {"HYPE", {.asset = 159, .sz_decimals = 2}}};
    const std::string_view text(reinterpret_cast<const char*>(data), size);

    attempt([&] {
        const MarketFrame f = market.parse(1'798'040'700'115'000'000, text);
        if (const auto* b = std::get_if<core::Bbo>(&f.msg); f.kind == MarketFrame::Kind::Bbo)
            check(b && b->bid > 0 && b->ask > b->bid && b->bid_qty > 0 && b->ask_qty > 0);
        if (const auto* k = std::get_if<core::Kline>(&f.msg); f.kind == MarketFrame::Kind::Candle)
            check(k && k->low > 0 && k->low <= k->open && k->low <= k->close &&
                  k->high >= k->open && k->high >= k->close && k->volume >= 0);
        if (const auto* x = std::get_if<core::Funding>(&f.msg);
            f.kind == MarketFrame::Kind::Funding)
            check(x && x->mark > 0 && x->index > 0);
    });
    attempt([&] {
        for (const auto& k : account.candles(text, btc, 1))
            check(k.low > 0 && k.high >= k.low);
    });
    attempt([&] {
        const PrivateFrame f = account.frame(text, universe);
        for (const auto& u : f.orders)
            check(u.order.price > 0 && u.order.qty > 0 && u.order.remaining >= 0 &&
                  u.order.remaining <= u.order.qty);
        for (const auto& x : f.fills)
            check(x.price > 0 && x.qty > 0 && x.time_ms > 0);
    });
    attempt([&] { (void)account.exchange(text); });
    attempt([&] {
        for (const auto& p : account.account(text, universe).positions)
            check(p.qty != 0 || !p.problem.empty()); // 数量是 0 的一定写了原因
    });
    attempt([&] {
        std::string unknown;
        (void)account.open_orders(text, universe, unknown);
    });
    attempt([&] { check(!account.universe(text).empty()); });
    attempt([&] { (void)account.order_status(text, universe); });
    attempt([&] { (void)account.funding(text); });
    attempt([&] { check(account.actions_left(text) >= 0); });
    attempt([&] {
        const auto [bid, ask] = account.top_of_book(text, 1);
        check(bid >= 0 && ask >= 0 && (ask == 0 || ask > bid));
    });
    return 0;
}

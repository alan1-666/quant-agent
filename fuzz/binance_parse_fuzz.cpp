// 币安的帧和应答都来自网络，解析器要扛住任意字节：只许抛 ParseError，
// 给出来的行情价格必须是正数、买价低于卖价。同一份输入每个解析函数都喂一遍。

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <variant>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/venues/binance/parser.hpp"

using namespace quant;
using namespace quant::venues::binance;

namespace {

void require(bool ok) {
    if (!ok)
        std::abort();
}
void check(const core::Kline& k) {
    require(k.low > 0 && k.low <= k.open && k.low <= k.close && k.high >= k.open &&
            k.high >= k.close && k.volume >= 0 && k.open_time_ns > 0);
}
template <class F> void attempt(F f) {
    try {
        f();
    } catch (const ParseError&) {
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const std::vector<core::Instrument> instruments{{.id = 1,
                                                            .venue = "binance_um",
                                                            .symbol = "BTCUSDT",
                                                            .price_exp = 2,
                                                            .qty_exp = 3,
                                                            .tick = 10,
                                                            .lot = 1}};
    static const Symbols symbols = index_symbols(instruments);
    static FrameParser parser(instruments);
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const core::Instrument& btc = instruments[0];

    attempt([&] {
        core::Msg m;
        if (!parser.parse(text, 1, m))
            return;
        if (const auto* b = std::get_if<core::Bbo>(&m))
            require(b->bid > 0 && b->bid < b->ask && b->bid_qty >= 0 && b->ask_qty >= 0);
        else if (const auto* f = std::get_if<core::Funding>(&m))
            require(f->mark > 0 && f->index > 0 && f->settled == 0);
        else
            check(std::get<core::Kline>(m));
    });
    attempt([&] {
        for (const auto& k : parse_klines(text, btc, 1))
            check(k);
    });
    attempt([&] {
        for (const auto& f : parse_funding_rates(text, btc, 1))
            require(f.mark > 0 && f.settled == 1);
    });
    attempt([&] {
        const UserEvent ev = parse_user_event(text, symbols);
        if (ev.trade)
            require(ev.trade->price > 0 && ev.trade->qty > 0 && ev.trade->id > 0);
    });
    attempt([&] {
        for (const auto& t : parse_trades(text, btc))
            require(t.price > 0 && t.qty > 0);
    });
    attempt([&] { (void)parse_orders(text, symbols); });
    attempt([&] { (void)parse_order(text, symbols); });
    attempt([&] {
        for (const auto& p : parse_positions(text, symbols))
            require(p.position != 0);
    });
    attempt([&] { (void)parse_account(text); });
    attempt([&] { (void)parse_listen_key(text); });
    attempt([&] { (void)parse_server_time_ms(text); });
    if (const auto id = parse_client_order_id(text))
        require(client_order_id(id) == text);
    return 0;
}

#include "gateway_factory.hpp"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "fake_gateway.hpp"

namespace quant::trader {

std::unique_ptr<venues::Gateway> make_gateway(const VenueSettings& settings,
                                              venues::MarketConfig market,
                                              const std::vector<LiveAccount>& live, Clock clock) {
    if (settings.gateway == "fake") {
        FakeGateway::Options o;
        o.clock = std::move(clock);
        o.poll_ns = settings.options.value("poll_ms", std::int64_t{200}) * 1'000'000;
        if (o.poll_ns <= 0)
            throw std::invalid_argument("假网关的 poll_ms 要大于 0");
        for (const auto& a : live)
            o.accounts.insert(a.account_id);
        return std::make_unique<FakeGateway>(settings.venue, std::move(market), std::move(o));
    }
    const std::pair<std::string_view, core::Venue> kReal[] = {
        {"binance", core::Venue::BinanceUm},
        {"hyperliquid", core::Venue::Hyperliquid},
        {"uniswap_v3", core::Venue::UniswapV3Arb}};
    for (const auto& [name, venue] : kReal)
        if (settings.gateway == name && settings.venue != venue)
            throw std::invalid_argument("网关 " + settings.gateway + " 不是给 " +
                                        std::string(core::to_string(settings.venue)) + " 用的");
    if (settings.gateway == "binance")
        return venues::binance::make_gateway(
            app::binance_config(settings.options, std::move(market), live));
    if (settings.gateway == "hyperliquid")
        return venues::hyperliquid::make_gateway(
            app::hyperliquid_config(settings.options, std::move(market), live));
    if (settings.gateway == "uniswap_v3")
        return venues::uniswap_v3::make_gateway(
            app::uniswap_config(settings.options, std::move(market), live));
    throw std::invalid_argument("不认识的网关种类 " + settings.gateway);
}

} // namespace quant::trader

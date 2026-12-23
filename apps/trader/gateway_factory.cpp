#include "gateway_factory.hpp"

#include <stdexcept>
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
    throw std::invalid_argument("不认识的网关种类 " + settings.gateway);
}

} // namespace quant::trader

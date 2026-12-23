#include "quant/core/msg.hpp"

#include <gtest/gtest.h>

#include <set>

using namespace quant::core;

namespace {

template <class... T> void collect(std::variant<T...>*, std::set<MsgType>& out) {
    (out.insert(T::kType), ...);
}

TEST(Msg, EveryTypeHasItsOwnNumber) {
    std::set<MsgType> seen;
    collect(static_cast<Msg*>(nullptr), seen);
    EXPECT_EQ(seen.size(), std::variant_size_v<Msg>);
}

TEST(Msg, VenueNamesRoundTrip) {
    for (Venue v : {Venue::BinanceUm, Venue::Hyperliquid, Venue::UniswapV3Arb})
        EXPECT_EQ(venue_from(to_string(v)), v);
    EXPECT_EQ(venue_from("okx"), Venue::None);
}

} // namespace

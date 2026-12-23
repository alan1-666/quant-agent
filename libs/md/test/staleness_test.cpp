#include "quant/md/staleness.hpp"

#include "quant/md/bar_sequence.hpp"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <vector>

using namespace quant::md;
using quant::core::MdStatus;
using quant::core::Venue;

namespace {

constexpr std::int64_t kSec = 1'000'000'000;
constexpr std::int64_t kT0 = 1'700'000'040 * kSec; // 整分钟

// 把产出写成好认的字符串，比如 "7:Stale 0:Ok"，顺便清空。
std::string drain(std::vector<MdStatus>& out) {
    std::string text;
    for (const auto& s : out) {
        EXPECT_EQ(s.venue, Venue::BinanceUm);
        const char* name = s.state == MdStatus::State::Ok      ? "Ok"
                           : s.state == MdStatus::State::Stale ? "Stale"
                                                               : "Unavailable";
        text += (text.empty() ? "" : " ") + std::to_string(s.instrument_id) + ":" + name;
    }
    out.clear();
    return text;
}

class StalenessTest : public ::testing::Test {
protected:
    static constexpr std::array<std::uint32_t, 2> kIds{7, 9};
    // 在这一分钟的第 30 秒启动
    Staleness s{Venue::BinanceUm, kIds, kT0 + 30 * kSec};
    std::vector<MdStatus> out;

    // 两个品种都恢复正常
    void warm_up(std::int64_t now) {
        s.set_connected(true, now, out);
        s.on_bbo(7, now, out);
        s.on_bbo(9, now, out);
        drain(out);
    }
};

TEST_F(StalenessTest, NothingIsOkUntilItHasBeenSeen) {
    s.check(kT0 + 31 * kSec, out);
    EXPECT_EQ(drain(out), "0:Unavailable 7:Stale 9:Stale");
    s.check(kT0 + 32 * kSec, out);
    EXPECT_EQ(drain(out), ""); // 没有变化就不报
    s.set_connected(true, kT0 + 33 * kSec, out);
    EXPECT_EQ(drain(out), "0:Ok");
    s.on_bbo(7, kT0 + 34 * kSec, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].recv_ts, kT0 + 34 * kSec);
    EXPECT_EQ(drain(out), "7:Ok");
    s.on_bbo(7, kT0 + 35 * kSec, out);
    EXPECT_EQ(drain(out), "");
}

TEST_F(StalenessTest, BboOlderThanTenSecondsIsStale) {
    warm_up(kT0 + 30 * kSec);
    s.on_bbo(9, kT0 + 35 * kSec, out);
    s.check(kT0 + 40 * kSec, out); // 正好 10 秒，还不算
    EXPECT_EQ(drain(out), "");
    s.check(kT0 + 40 * kSec + 1, out);
    EXPECT_EQ(drain(out), "7:Stale");
    s.on_bbo(7, kT0 + 41 * kSec, out);
    EXPECT_EQ(drain(out), "7:Ok");
}

TEST_F(StalenessTest, KlineLaterThanFiveSecondsAfterCloseIsStale) {
    warm_up(kT0 + 30 * kSec);
    const auto keep_quotes = [&](std::int64_t now) {
        s.on_bbo(7, now, out);
        s.on_bbo(9, now, out);
    };
    // 启动时这一分钟的线在 60 秒收盘，65 秒以后还没到才算迟
    keep_quotes(kT0 + 65 * kSec);
    EXPECT_EQ(drain(out), "");
    s.on_kline(9, kT0, kT0 + 65 * kSec, out);
    s.check(kT0 + 65 * kSec + 1, out);
    EXPECT_EQ(drain(out), "7:Stale");
    s.on_kline(9, kT0 - kMinuteNs, kT0 + 66 * kSec, out); // 9 已经有新的一根，补来更早的不往回退
    EXPECT_EQ(drain(out), "");
    s.on_bbo(7, kT0 + 66 * kSec, out); // 报价来了也没用，缺的是 K 线
    EXPECT_EQ(drain(out), "");
    s.on_kline(7, kT0 - kMinuteNs, kT0 + 67 * kSec, out); // 补来的是更早的一根
    EXPECT_EQ(drain(out), "");
    s.on_kline(7, kT0, kT0 + 68 * kSec, out);
    EXPECT_EQ(drain(out), "7:Ok");
    // 下一根的期限跟着往后一分钟
    keep_quotes(kT0 + 125 * kSec);
    EXPECT_EQ(drain(out), "");
    keep_quotes(kT0 + 126 * kSec);
    EXPECT_EQ(drain(out), "7:Stale 9:Stale");
}

TEST_F(StalenessTest, DisconnectReportsVenueFirstAndRecoveryReportsItLast) {
    warm_up(kT0 + 30 * kSec);
    s.set_connected(false, kT0 + 32 * kSec, out);
    EXPECT_EQ(drain(out), "0:Unavailable 7:Stale 9:Stale"); // 断线前的报价一律作废
    s.set_connected(false, kT0 + 33 * kSec, out);
    EXPECT_EQ(drain(out), "");
    // 断线时才处理到的旧报价
    s.on_bbo(7, kT0 + 34 * kSec, out);
    EXPECT_EQ(drain(out), "7:Ok");
    // 场所报 Ok 之前，必须先把品种报成陈旧
    s.set_connected(true, kT0 + 35 * kSec, out);
    EXPECT_EQ(drain(out), "7:Stale 0:Ok");
}

// 断得再短，重连后也要等到新报价才算正常。
TEST_F(StalenessTest, QuotesFromBeforeAShortDisconnectDoNotCount) {
    warm_up(kT0 + 30 * kSec);
    s.set_connected(false, kT0 + 32 * kSec, out);
    s.set_connected(true, kT0 + 33 * kSec, out);
    EXPECT_EQ(drain(out), "0:Unavailable 7:Stale 9:Stale 0:Ok");
    s.check(kT0 + 34 * kSec, out);
    EXPECT_EQ(drain(out), "");
    s.on_bbo(7, kT0 + 34 * kSec, out);
    EXPECT_EQ(drain(out), "7:Ok");
    s.set_connected(true, kT0 + 35 * kSec, out); // 本来就连着，不作废
    EXPECT_EQ(drain(out), "");
}

TEST_F(StalenessTest, UnknownInstrumentThrows) {
    EXPECT_THROW(s.on_bbo(8, kT0, out), std::out_of_range);
    EXPECT_THROW(s.on_kline(8, kT0, kT0, out), std::out_of_range);
}

} // namespace

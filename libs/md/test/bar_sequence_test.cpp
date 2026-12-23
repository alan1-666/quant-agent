#include "quant/md/bar_sequence.hpp"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <random>
#include <stdexcept>
#include <vector>

using namespace quant::md;
using quant::core::Kline;
using Result = BarSequence::Result;

namespace {

constexpr std::int64_t kStart = 1'700'000'040'000'000'000; // 整分钟

// 第 i 分钟的线。内容由 i 决定。
Kline bar(int i, bool backfill = false) {
    Kline k;
    k.open_time_ns = kStart + i * kMinuteNs;
    k.recv_ts = k.open_time_ns + kMinuteNs + (backfill ? 999 : 1);
    k.instrument_id = 7;
    k.backfill = backfill;
    k.open = 100 + i;
    k.high = 110 + i;
    k.low = 90 + i;
    k.close = 105 + i;
    k.volume = 1000 + i;
    return k;
}

std::vector<int> minutes(const std::vector<Kline>& bars) {
    std::vector<int> out;
    for (const auto& b : bars)
        out.push_back(static_cast<int>((b.open_time_ns - kStart) / kMinuteNs));
    return out;
}

TEST(BarSequence, HoldsBarsBehindAGapUntilItIsFilled) {
    BarSequence s(7);
    std::vector<Kline> out;
    EXPECT_EQ(s.next_open_ns(), 0);
    EXPECT_EQ(s.push(bar(0), out), Result::Released);
    EXPECT_EQ(s.push(bar(1), out), Result::Released);
    EXPECT_FALSE(s.gap());
    // 断线：第 2、3、4 分钟没收到，5 和 7 到了
    EXPECT_EQ(s.push(bar(5), out), Result::Held);
    EXPECT_EQ(s.push(bar(7), out), Result::Held);
    EXPECT_EQ(minutes(out), (std::vector{0, 1}));
    EXPECT_EQ(s.gap(), (Gap{kStart + 2 * kMinuteNs, kStart + 5 * kMinuteNs}));
    // 补数按倒序来，也只在能接上时放出
    EXPECT_EQ(s.push(bar(4, true), out), Result::Held);
    EXPECT_EQ(s.gap(), (Gap{kStart + 2 * kMinuteNs, kStart + 4 * kMinuteNs}));
    EXPECT_EQ(s.push(bar(3, true), out), Result::Held);
    EXPECT_EQ(s.push(bar(2, true), out), Result::Released);
    EXPECT_EQ(minutes(out), (std::vector{0, 1, 2, 3, 4, 5}));
    // 前一个洞补完，露出后一个
    EXPECT_EQ(s.gap(), (Gap{kStart + 6 * kMinuteNs, kStart + 7 * kMinuteNs}));
    EXPECT_EQ(s.push(bar(6, true), out), Result::Released);
    EXPECT_EQ(minutes(out), (std::vector{0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_FALSE(s.gap());
    EXPECT_EQ(s.next_open_ns(), kStart + 8 * kMinuteNs);
    EXPECT_EQ(out[4].backfill, 1u); // 原样放出，来源标记还在
    EXPECT_EQ(out[5].backfill, 0u);
    EXPECT_EQ(s.duplicates(), 0u);
}

TEST(BarSequence, CountsDuplicatesAndConflicts) {
    BarSequence s(7);
    std::vector<Kline> out;
    for (int i = 0; i < 3; ++i)
        s.push(bar(i), out);
    // 收到时间和来源不同不算内容不同
    EXPECT_EQ(s.push(bar(1, true), out), Result::Duplicate);
    auto changed = bar(1, true);
    changed.volume += 1;
    EXPECT_EQ(s.push(changed, out), Result::Conflict);
    // 还存着没放出的也一样核对，保留先来的
    s.push(bar(4), out);
    changed = bar(4, true);
    changed.close -= 1;
    EXPECT_EQ(s.push(changed, out), Result::Conflict);
    EXPECT_EQ(s.push(bar(4), out), Result::Duplicate);
    s.push(bar(3), out);
    EXPECT_EQ(minutes(out), (std::vector{0, 1, 2, 3, 4}));
    EXPECT_EQ(out[4].close, bar(4).close);
    EXPECT_EQ(s.duplicates(), 4u);
    EXPECT_EQ(s.conflicts(), 2u);
    // 比第一根还早的：没有内容可核对，只算重复
    changed = bar(-1);
    EXPECT_EQ(s.push(changed, out), Result::Duplicate);
    EXPECT_EQ(s.conflicts(), 2u);
}

TEST(BarSequence, ComparesAgainstTheRightBarAfterHistoryIsTrimmed) {
    BarSequence s(7);
    std::vector<Kline> out;
    const int n = static_cast<int>(BarSequence::kHistory) + 10;
    for (int i = 0; i < n; ++i)
        s.push(bar(i), out);
    EXPECT_EQ(s.push(bar(10), out), Result::Duplicate); // 还记得的最早一根
    EXPECT_EQ(s.push(bar(n - 1), out), Result::Duplicate);
    auto changed = bar(10);
    changed.open += 1;
    EXPECT_EQ(s.push(changed, out), Result::Conflict);
    changed = bar(9); // 已经忘了，不核对
    changed.open += 1;
    EXPECT_EQ(s.push(changed, out), Result::Duplicate);
}

TEST(BarSequence, StartsWhereItIsTold) {
    BarSequence s(7, kStart);
    std::vector<Kline> out;
    EXPECT_EQ(s.push(bar(-1), out), Result::Duplicate);
    EXPECT_EQ(s.push(bar(2), out), Result::Held);
    EXPECT_EQ(s.gap(), (Gap{kStart, kStart + 2 * kMinuteNs}));
    EXPECT_TRUE(out.empty());
}

TEST(BarSequence, RejectsBadInput) {
    EXPECT_THROW(BarSequence(7, 1), std::invalid_argument);
    BarSequence s(7);
    std::vector<Kline> out;
    auto b = bar(0);
    b.open_time_ns += 1;
    EXPECT_THROW(s.push(b, out), std::invalid_argument);
    b.open_time_ns = 0;
    EXPECT_THROW(s.push(b, out), std::invalid_argument);
    b = bar(0);
    b.instrument_id = 8;
    EXPECT_THROW(s.push(b, out), std::invalid_argument);
    EXPECT_TRUE(out.empty());
}

// 随机丢、乱序、重复地喂，缺的按 gap() 从「REST」补。放出来的必须正好是 0、1、2……一根不差。
TEST(BarSequence, RandomDeliveryAlwaysYieldsTheFullSequence) {
    std::mt19937 rng(3);
    for (int round = 0; round < 200; ++round) {
        constexpr int kBars = 300;
        BarSequence s(7, kStart);
        std::vector<Kline> out;
        for (int i = 0; i < kBars; ++i) {
            if (i < kBars - 1 && rng() % 4 == 0)
                continue; // 实时的丢了
            s.push(bar(i), out);
            if (rng() % 5 == 0)
                s.push(bar(std::max(0, i - static_cast<int>(rng() % 20))), out);
            if (const auto gap = s.gap(); gap && rng() % 3 == 0) {
                std::vector<Kline> rest;
                for (auto t = gap->from_ns; t < gap->to_ns; t += kMinuteNs)
                    rest.push_back(bar(static_cast<int>((t - kStart) / kMinuteNs), true));
                std::ranges::shuffle(rest, rng);
                for (const auto& b : rest)
                    s.push(b, out);
            }
        }
        while (const auto gap = s.gap())
            s.push(bar(static_cast<int>((gap->from_ns - kStart) / kMinuteNs), true), out);
        const auto got = minutes(out);
        ASSERT_EQ(got.size(), static_cast<std::size_t>(kBars));
        for (int i = 0; i < kBars; ++i)
            ASSERT_EQ(got[static_cast<std::size_t>(i)], i);
        EXPECT_EQ(s.conflicts(), 0u);
    }
}

} // namespace

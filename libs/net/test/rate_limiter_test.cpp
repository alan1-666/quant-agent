#include "quant/net/rate_limiter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

#include "backoff.hpp"

using namespace quant::net;

namespace {
constexpr std::int64_t kSec = 1'000'000'000, kMin = 60 * kSec;
constexpr std::int64_t kT0 = 1'000 * kSec;
} // namespace

TEST(RateLimiter, 用完要等恢复的时间不多不少) {
    // 容量 10，每分钟恢复 60 个，就是每秒 1 个
    RateLimiter r(10, 60, kMin, kT0);
    EXPECT_EQ(r.wait_ns(10, kT0), 0);
    EXPECT_TRUE(r.try_acquire(7, kT0));
    EXPECT_EQ(r.wait_ns(3, kT0), 0);
    EXPECT_EQ(r.wait_ns(5, kT0), 2 * kSec);
    EXPECT_FALSE(r.try_acquire(5, kT0 + 2 * kSec - 1));
    EXPECT_EQ(r.wait_ns(5, kT0 + 2 * kSec - 1), 1);
    EXPECT_TRUE(r.try_acquire(5, kT0 + 2 * kSec));
    // 攒不过容量：隔再久也只有 10 个
    EXPECT_TRUE(r.try_acquire(10, kT0 + 1'000 * kMin));
    EXPECT_FALSE(r.try_acquire(1, kT0 + 1'000 * kMin));
}

TEST(RateLimiter, 除不尽时不累积误差) {
    // 每 7 纳秒恢复 3 个。每纳秒问一次，和理论值逐次对：恢复了 floor(3t/7) 个
    RateLimiter r(1'000, 3, 7, 0);
    ASSERT_TRUE(r.try_acquire(1'000, 0));
    std::int64_t taken = 0;
    for (std::int64_t t = 1; t <= 700; ++t) {
        while (r.try_acquire(1, t))
            ++taken;
        ASSERT_EQ(taken, 3 * t / 7) << t;
    }
    EXPECT_EQ(taken, 300);
}

TEST(RateLimiter, 时间倒退不多给) {
    RateLimiter r(1, 1, kSec, kT0);
    EXPECT_TRUE(r.try_acquire(1, kT0));
    EXPECT_FALSE(r.try_acquire(1, kT0 - 100 * kSec));
    EXPECT_FALSE(r.try_acquire(1, kT0 + kSec - 1));
    EXPECT_TRUE(r.try_acquire(1, kT0 + kSec));
}

TEST(RateLimiter, 按服务器的已用权重校正_只减不加) {
    RateLimiter r(1'200, 1'200, kMin, kT0);
    r.on_used(1'000, 2'400, kT0); // 服务器还剩 1400，比桶里多，不动
    EXPECT_EQ(r.wait_ns(1'200, kT0), 0);
    r.on_used(2'300, 2'400, kT0); // 只剩 100
    EXPECT_EQ(r.wait_ns(100, kT0), 0);
    EXPECT_EQ(r.wait_ns(120, kT0), kSec); // 每秒恢复 20
    r.on_used(0, 2'400, kT0);             // 不会因此变多
    EXPECT_EQ(r.wait_ns(120, kT0), kSec);
    r.on_used(9'999, 2'400, kT0); // 超用了，清零
    EXPECT_EQ(r.wait_ns(20, kT0), kSec);
}

TEST(RateLimiter, 被限频后封住) {
    RateLimiter r(10, 10, kSec, kT0);
    r.on_response(200, "99", kT0);
    r.on_response(503, "99", kT0);
    EXPECT_EQ(r.wait_ns(1, kT0), 0);

    r.on_response(429, "7", kT0);
    EXPECT_EQ(r.wait_ns(1, kT0), 7 * kSec);
    EXPECT_FALSE(r.try_acquire(1, kT0 + 7 * kSec - 1));
    // 晚到的、更短的封禁不会提前解开
    r.on_response(429, "1", kT0 + kSec);
    EXPECT_EQ(r.wait_ns(1, kT0 + kSec), 6 * kSec);
    EXPECT_TRUE(r.try_acquire(1, kT0 + 7 * kSec));

    // 没给，或者给的不是秒数
    r.on_response(429, "", kT0 + 100 * kSec);
    EXPECT_EQ(r.wait_ns(1, kT0 + 100 * kSec), 60 * kSec);
    r.on_response(418, "Wed, 21 Oct 2026 07:28:00 GMT", kT0 + 100 * kSec);
    EXPECT_EQ(r.wait_ns(1, kT0 + 100 * kSec), 300 * kSec);
    // 大得离谱的数字不会溢出成「不封」
    r.on_response(418, "99999999999999999999999", kT0 + 100 * kSec);
    EXPECT_GT(r.wait_ns(1, kT0 + 100 * kSec), 3 * 86'400 * kSec);
}

TEST(RateLimiter, 参数不对就抛) {
    EXPECT_THROW(RateLimiter(0, 1, 1, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(1, 0, 1, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(1, 1, 0, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(std::numeric_limits<std::int64_t>::max() / kMin, 1, kMin, 0),
                 std::invalid_argument);
    RateLimiter r(10, 1, kSec, 0);
    EXPECT_THROW(r.wait_ns(11, 0), std::invalid_argument); // 永远等不到
    EXPECT_THROW(r.wait_ns(0, 0), std::invalid_argument);
    EXPECT_THROW(r.on_used(-1, 10, 0), std::invalid_argument);
    EXPECT_THROW(r.block_for(-1, 0), std::invalid_argument);
}

TEST(Backoff, 翻倍封顶带抖动) {
    using std::chrono::milliseconds;
    const auto range = [](unsigned failures) {
        std::int64_t lo = std::numeric_limits<std::int64_t>::max(), hi = 0;
        for (std::uint64_t rnd = 0; rnd < 400; ++rnd) {
            // 乘一个大的奇数把取样点铺开
            const auto d = backoff_delay(milliseconds(500), milliseconds(30'000), failures,
                                         rnd * 0x9E3779B97F4A7C15ULL)
                               .count();
            lo = std::min(lo, d);
            hi = std::max(hi, d);
        }
        return std::pair(lo / 1e9, hi / 1e9);
    };
    for (const auto& [failures, top] : {std::pair(0u, 0.5),
                                        {1u, 1.0},
                                        {2u, 2.0},
                                        {5u, 16.0},
                                        {6u, 30.0},
                                        {7u, 30.0},
                                        {4'000'000'000u, 30.0}}) {
        const auto [lo, hi] = range(failures);
        EXPECT_GE(lo, top / 2);
        EXPECT_LE(hi, top);
        EXPECT_LT(lo, top * 0.55) << "抖动没铺开";
        EXPECT_GT(hi, top * 0.95) << "抖动没铺开";
    }
}

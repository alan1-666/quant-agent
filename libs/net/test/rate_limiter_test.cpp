#include "quant/net/rate_limiter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>

#include "backoff.hpp"

using namespace quant::net;

namespace {
constexpr std::int64_t kSec = 1'000'000'000, kMin = 60 * kSec;
constexpr std::int64_t kT0 = 1'000 * kSec;
} // namespace

// 用完要等恢复的时间不多不少
TEST(RateLimiter, WaitsExactlyUntilRefilled) {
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

// 除不尽时不累积误差
TEST(RateLimiter, NoRoundingDrift) {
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

// 时间倒退不多给
TEST(RateLimiter, ClockGoingBackGivesNothing) {
    RateLimiter r(1, 1, kSec, kT0);
    EXPECT_TRUE(r.try_acquire(1, kT0));
    EXPECT_FALSE(r.try_acquire(1, kT0 - 100 * kSec));
    EXPECT_FALSE(r.try_acquire(1, kT0 + kSec - 1));
    EXPECT_TRUE(r.try_acquire(1, kT0 + kSec));
}

// 服务器说快用完了，窗口结束前不再恢复
TEST(RateLimiter, ServerBudgetDoesNotRefillUntilWindowEnds) {
    const std::int64_t end = kT0 + 40 * kSec;
    RateLimiter r(1'200, 1'200, kMin, kT0);
    r.on_used(1'000, 2'400, end, kT0); // 服务器还剩 1400，比桶里多，桶说了算
    EXPECT_EQ(r.wait_ns(1'200, kT0), 0);
    r.on_used(2'300, 2'400, end, kT0); // 只剩 100
    EXPECT_EQ(r.wait_ns(120, kT0), 40 * kSec);
    EXPECT_TRUE(r.try_acquire(60, kT0));
    EXPECT_TRUE(r.try_acquire(40, kT0 + kSec));
    EXPECT_EQ(r.wait_ns(1, kT0 + kSec), 39 * kSec); // 100 个用完了，等到窗口结束
    EXPECT_FALSE(r.try_acquire(1, end - 1));
    EXPECT_TRUE(r.try_acquire(1'200, end));   // 窗口结束，回到只由桶管
    r.on_used(9'999, 2'400, end + kMin, end); // 超用了，当作一个不剩
    EXPECT_EQ(r.wait_ns(1, end), kMin);
}

// 在途的请求从剩余里扣掉
TEST(RateLimiter, InFlightCountsAgainstServerBudget) {
    // 别的程序已经用了 1400。自己发了 20 和 400，20 的响应先回来，报 1420，不含那 400。
    RateLimiter r(1'200, 1'200, kMin, kT0);
    ASSERT_TRUE(r.try_acquire(20, kT0));
    ASSERT_TRUE(r.try_acquire(400, kT0));
    r.on_done(20);
    r.on_used(1'420, 2'400, kT0 + kMin, kT0);
    EXPECT_EQ(r.wait_ns(580, kT0), 0); // 1400 + 20 + 400 + 580 = 2400
    EXPECT_EQ(r.wait_ns(581, kT0), kMin);
    r.on_done(400);
    EXPECT_THROW(r.on_done(1), std::invalid_argument); // 多调了一次
}

// 响应乱序和跨窗口
TEST(RateLimiter, OutOfOrderAndCrossWindowReports) {
    const std::int64_t end = kT0 + 10 * kSec;
    RateLimiter r(1'200, 1'200, kMin, kT0);
    r.on_used(2'300, 2'400, end, kT0);
    r.on_used(2'000, 2'400, end + 5, kT0); // 晚到的旧数字；结束时刻差几纳秒，还是同一个窗口
    EXPECT_EQ(r.wait_ns(101, kT0), 10 * kSec + 5);
    // 新窗口的第一个数字直接取代旧的，不和旧的比谁小，哪怕旧的按它自己的算法还差一点才结束
    r.on_used(100, 2'400, end + kMin, end);
    EXPECT_EQ(r.wait_ns(1'200, end), 0);
    // 上个窗口发的请求，新窗口才收到响应：不能算到新窗口头上
    r.on_used(2'400, 2'400, end, end);
    EXPECT_EQ(r.wait_ns(1'200, end), 0);
}

// 对着固定窗口的假交易所不超发
TEST(RateLimiter, NeverExceedsFixedWindowExchange) {
    // 交易所：每分钟最多 2400，整分钟清零。第 10 秒时进程重启，桶是满的，窗口里已经用了 1900。
    // 每 10 毫秒想发一个权重 20 的；到交易所要 40 毫秒，再过 60 毫秒收到响应。
    struct Sent {
        std::int64_t at, window_end, used = -1;
    };
    constexpr std::int64_t kMs = 1'000'000;
    std::deque<Sent> flying;
    RateLimiter r(1'200, 1'200, kMin, 10 * kSec);
    std::int64_t used = 1'900, used_first = 0, window = 0;
    bool synced = false;
    for (std::int64_t now = 10 * kSec; now < 2 * kMin; now += 10 * kMs) {
        if (now / kMin != window) {
            window = now / kMin;
            used_first = std::exchange(used, 0);
        }
        for (Sent& s : flying)
            if (s.used < 0 && now >= s.at + 40 * kMs) {
                s.used = used += 20;
                ASSERT_LE(used, 2'400) << "第 " << now / kSec << " 秒超发";
            }
        while (!flying.empty() && now >= flying.front().at + 100 * kMs) {
            r.on_done(20);
            r.on_used(flying.front().used, 2'400, flying.front().window_end, now);
            flying.pop_front();
            synced = true;
        }
        // 启动后先发一个，拿到已用权重再放开发
        if ((synced || flying.empty()) && r.try_acquire(20, now))
            flying.push_back({.at = now, .window_end = (now / kMin + 1) * kMin});
    }
    EXPECT_GE(used_first, 2'300); // 也不能因为保守就白白浪费
    EXPECT_GE(used, 2'300);       // 新窗口：桶里攒满的 1200 加上恢复的 1200
}

// 被限频后封住
TEST(RateLimiter, BlocksAfter429And418) {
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

// 参数不对就抛
TEST(RateLimiter, InvalidArgumentsThrow) {
    EXPECT_THROW(RateLimiter(0, 1, 1, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(1, 0, 1, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(1, 1, 0, 0), std::invalid_argument);
    EXPECT_THROW(RateLimiter(std::numeric_limits<std::int64_t>::max() / kMin, 1, kMin, 0),
                 std::invalid_argument);
    RateLimiter r(10, 1, kSec, 0);
    EXPECT_THROW(r.wait_ns(11, 0), std::invalid_argument); // 永远等不到
    EXPECT_THROW(r.wait_ns(0, 0), std::invalid_argument);
    EXPECT_THROW(r.on_used(-1, 10, kSec, 0), std::invalid_argument);
    EXPECT_THROW(r.on_used(1, 0, kSec, 0), std::invalid_argument);
    EXPECT_THROW(r.on_used(1, 10, 1'700'000'000 * kSec, kT0), std::invalid_argument); // 传成了 UTC
    EXPECT_THROW(r.on_done(1), std::invalid_argument);
    EXPECT_THROW(r.block_for(-1, 0), std::invalid_argument);
}

// 翻倍封顶带抖动
TEST(Backoff, DoublesCapsAndJitters) {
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

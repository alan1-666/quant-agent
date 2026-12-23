#include "quant/core/clock.hpp"
#include "quant/core/idle.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <gtest/gtest.h>
#include <thread>

using namespace quant::core;

namespace {

TEST(Idle, SleepDoublesUpToOneMillisecond) {
    constexpr auto kAwake = Idle::kSpins + Idle::kYields;
    EXPECT_EQ(Idle::sleep_ns(0), 0);
    EXPECT_EQ(Idle::sleep_ns(kAwake - 1), 0);
    EXPECT_EQ(Idle::sleep_ns(kAwake), 1'000);
    EXPECT_EQ(Idle::sleep_ns(kAwake + 1), 2'000);
    EXPECT_EQ(Idle::sleep_ns(kAwake + 9), 512'000);
    EXPECT_EQ(Idle::sleep_ns(kAwake + 10), 1'000'000);
    EXPECT_EQ(Idle::sleep_ns(UINT32_MAX), 1'000'000);
}

// 线程的 CPU 时间不受机器忙不忙影响，用它判断到底有没有在睡。
std::int64_t cpu_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

TEST(Idle, BackoffReallySleepsAndResetWakesItUp) {
    Idle idle;
    for (std::uint32_t i = 0; i < Idle::kSpins + Idle::kYields + 11; ++i)
        idle.wait();
    // 已经退到最长的 1 毫秒
    auto wall = mono_now_ns(), cpu = cpu_ns();
    for (int i = 0; i < 20; ++i)
        idle.wait();
    wall = mono_now_ns() - wall;
    cpu = cpu_ns() - cpu;
    EXPECT_GE(wall, 20 * 900'000);
    EXPECT_LT(cpu, wall / 2);
    // 复位之后从自旋重新开始。被系统切走一次也会变慢，所以取几次里最快的
    std::int64_t best = INT64_MAX;
    for (int i = 0; i < 20; ++i) {
        idle.reset();
        const auto start = mono_now_ns();
        idle.wait();
        best = std::min(best, mono_now_ns() - start);
    }
    EXPECT_LT(best, 500'000);
}

TEST(Idle, BusySpinNeverSleeps) {
    Idle idle(IdleStrategy::BusySpin);
    const auto start = mono_now_ns();
    for (int i = 0; i < 100'000; ++i)
        idle.wait();
    EXPECT_LT(mono_now_ns() - start, 5'000'000'000); // 睡着的话要 100 秒以上
}

TEST(Pin, ReportsWhetherItWorked) {
    std::thread([] {
        EXPECT_FALSE(pin_this_thread(-1));
        EXPECT_FALSE(pin_this_thread(1 << 20));
#ifdef __linux__
        const int cpu = ::sched_getcpu();
        ASSERT_TRUE(pin_this_thread(cpu));
        EXPECT_EQ(::sched_getcpu(), cpu);
#else
        EXPECT_FALSE(pin_this_thread(0));
#endif
    }).join();
}

TEST(Clock, UnitsAndDirection) {
    EXPECT_GT(utc_now_ns(), 1'700'000'000'000'000'000); // 2023 年以后，单位确实是纳秒
    EXPECT_LT(utc_now_ns(), 4'000'000'000'000'000'000);
    const auto a = mono_now_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto d = mono_now_ns() - a;
    EXPECT_GE(d, 2'000'000);
    EXPECT_LT(d, 10'000'000'000);
}

} // namespace

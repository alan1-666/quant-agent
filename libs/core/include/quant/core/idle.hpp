#pragma once

// 轮询线程（core、strategy、recorder）在队列都空时怎么等（架构文档 §2.1）。用法：
//
//   Idle idle(IdleStrategy::Backoff);
//   while (running) {
//       if (poll_all_queues()) idle.reset(); else idle.wait();
//   }
//
// Backoff：先自旋，再让出 CPU，再睡，睡的时间逐次翻倍到 1 毫秒为止。忙时反应快，闲时不占 CPU。
// BusySpin：一直自旋，占满一个核，只在量延迟时配合绑核用。

#include <algorithm>
#include <cstdint>
#include <ctime>

#include <sched.h>
#ifdef __linux__
#include <pthread.h>
#endif

namespace quant::core {

enum class IdleStrategy { Backoff, BusySpin };

// 告诉 CPU 这是自旋等待：降低功耗，也少占同一个物理核上另一个超线程的资源。
inline void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

class Idle {
public:
    explicit Idle(IdleStrategy strategy = IdleStrategy::Backoff) : strategy_(strategy) {}

    void reset() { idle_rounds_ = 0; }

    void wait() {
        if (strategy_ == IdleStrategy::BusySpin || idle_rounds_ < kSpins) {
            ++idle_rounds_;
            cpu_relax();
        } else if (idle_rounds_ < kSpins + kYields) {
            ++idle_rounds_;
            ::sched_yield();
        } else {
            const timespec t{0, static_cast<long>(sleep_ns(idle_rounds_))};
            if (t.tv_nsec < kMaxSleepNs)
                ++idle_rounds_;
            ::nanosleep(&t, nullptr); // 被信号打断就早醒一会儿，没有坏处
        }
    }

    // 连续空转了 rounds 轮之后，这一轮该睡多久。0 表示还在自旋或让出 CPU 的阶段。
    static constexpr std::int64_t sleep_ns(std::uint32_t rounds) {
        if (rounds < kSpins + kYields)
            return 0;
        const std::uint32_t doublings = std::min(rounds - kSpins - kYields, 20u);
        return std::min(std::int64_t{1000} << doublings, kMaxSleepNs);
    }

    static constexpr std::uint32_t kSpins = 100, kYields = 100;
    static constexpr std::int64_t kMaxSleepNs = 1'000'000;

private:
    IdleStrategy strategy_;
    std::uint32_t idle_rounds_ = 0;
};

// 把当前线程绑到一个核上。返回 false 表示没绑成：核号不存在，或者系统不支持（Mac）。
inline bool pin_this_thread([[maybe_unused]] int cpu) {
#ifdef __linux__
    if (cpu < 0 || cpu >= CPU_SETSIZE)
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return ::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) == 0;
#else
    return false;
#endif
}

} // namespace quant::core

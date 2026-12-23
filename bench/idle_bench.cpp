// X2：退避等待对比忙等。看两样：消息来了多久能处理到（单跳延迟），以及消费线程占多少 CPU。
// 参数是平均多久来一条消息（微秒）。Linux 上想绑核：QUANT_BENCH_CPUS=2,3（生产方,消费方）。
// 记录见 docs/perf/x2-idle.md。
#include <benchmark/benchmark.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <random>
#include <thread>

#include "quant/core/clock.hpp"
#include "quant/core/histogram.hpp"
#include "quant/core/idle.hpp"
#include "quant/core/spsc_ring.hpp"

using namespace quant::core;

namespace {

std::int64_t thread_cpu_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

void pin_if_asked(bool producer) {
    const char* cpus = std::getenv("QUANT_BENCH_CPUS");
    int p = 0, c = 0;
    if (cpus == nullptr)
        return;
    if (std::sscanf(cpus, "%d,%d", &p, &c) != 2 || !pin_this_thread(producer ? p : c)) {
        std::fprintf(stderr, "绑核失败：QUANT_BENCH_CPUS=%s\n", cpus);
        std::exit(1);
    }
}

void Wait(benchmark::State& state, IdleStrategy strategy) {
    const std::int64_t mean_gap_ns = state.range(0) * 1000;
    const auto count = static_cast<int>(1'000'000'000 / mean_gap_ns); // 每轮约 1 秒
    auto hist = std::make_unique<Histogram>();
    std::int64_t cpu = 0, wall = 0;
    for (auto _ : state) {
        spsc_ring<std::int64_t, 1024> ring;
        std::thread consumer([&] {
            pin_if_asked(false);
            Idle idle(strategy);
            const auto cpu0 = thread_cpu_ns(), wall0 = mono_now_ns();
            for (int got = 0; got < count;) {
                std::int64_t sent;
                if (ring.try_pop(sent)) {
                    hist->record(mono_now_ns() - sent);
                    ++got;
                    idle.reset();
                } else {
                    idle.wait();
                }
            }
            cpu += thread_cpu_ns() - cpu0;
            wall += mono_now_ns() - wall0;
        });
        // 生产方自己忙等到点，免得它的睡眠误差混进来。间隔随机，免得和消费方的睡眠节奏对上
        std::thread producer([&] {
            pin_if_asked(true);
            std::mt19937 rng(1);
            std::uniform_int_distribution<std::int64_t> gap(0, 2 * mean_gap_ns);
            auto next = mono_now_ns();
            for (int i = 0; i < count; ++i) {
                next += gap(rng);
                while (mono_now_ns() < next)
                    cpu_relax();
                while (!ring.try_push(mono_now_ns()))
                    cpu_relax();
            }
        });
        producer.join();
        consumer.join();
    }
    state.counters["p50_ns"] = static_cast<double>(hist->quantile(0.5));
    state.counters["p99_ns"] = static_cast<double>(hist->quantile(0.99));
    state.counters["max_ns"] = static_cast<double>(hist->max());
    state.counters["cpu_pct"] = 100.0 * static_cast<double>(cpu) / static_cast<double>(wall);
}

BENCHMARK_CAPTURE(Wait, backoff, IdleStrategy::Backoff)
    ->Arg(10)
    ->Arg(1000)
    ->Arg(20'000)
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(3);
BENCHMARK_CAPTURE(Wait, busy_spin, IdleStrategy::BusySpin)
    ->Arg(10)
    ->Arg(1000)
    ->Arg(20'000)
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(3);

} // namespace

// X2：退避等待对比忙等。看两样：消息来了多久能处理到（单跳延迟），以及消费线程占多少 CPU。
// 参数是平均多久来一条消息（微秒）。
// 记录见 docs/perf/x2-idle.md。
#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <memory>
#include <random>
#include <thread>

#include "common.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/histogram.hpp"
#include "quant/core/idle.hpp"
#include "quant/core/spsc_ring.hpp"

using namespace quant::core;

namespace {

void Wait(benchmark::State& state, IdleStrategy strategy) {
    const std::int64_t mean_gap_ns = state.range(0) * 1000;
    // 每个基准只跑一轮，样本数在这里定：最稀的那档也要有 1000 条，p99 后面才有十来个样本。
    // 20 毫秒一条就要跑 20 秒
    const auto count = static_cast<int>(std::max<std::int64_t>(3'000'000'000 / mean_gap_ns, 1000));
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
    state.counters["samples"] = static_cast<double>(hist->count());
    state.counters["p50_ns"] = static_cast<double>(hist->quantile(0.5));
    state.counters["p99_ns"] = static_cast<double>(hist->quantile(0.99));
    state.counters["max_ns"] = static_cast<double>(hist->max());
    state.counters["cpu_pct"] = 100.0 * static_cast<double>(cpu) / static_cast<double>(wall);
}

// 睡一觉实际要多久。参数是要求睡的纳秒数，退避里会用到的几档。
// 上面「退避」那几行的尾巴有多长，主要由它决定。
void Sleep(benchmark::State& state) {
    pin_if_asked(false);
    Histogram hist;
    for (auto _ : state) {
        const timespec t{0, static_cast<long>(state.range(0))};
        const auto begin = mono_now_ns();
        ::nanosleep(&t, nullptr);
        hist.record(mono_now_ns() - begin);
    }
    state.counters["samples"] = static_cast<double>(hist.count());
    state.counters["p50_ns"] = static_cast<double>(hist.quantile(0.5));
    state.counters["p99_ns"] = static_cast<double>(hist.quantile(0.99));
    state.counters["max_ns"] = static_cast<double>(hist.max());
}
BENCHMARK(Sleep)->Arg(1'000)->Arg(64'000)->Arg(1'000'000)->UseRealTime()->Iterations(2000);

BENCHMARK_CAPTURE(Wait, backoff, IdleStrategy::Backoff)
    ->Arg(10)
    ->Arg(1000)
    ->Arg(20'000)
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(1);
BENCHMARK_CAPTURE(Wait, busy_spin, IdleStrategy::BusySpin)
    ->Arg(10)
    ->Arg(1000)
    ->Arg(20'000)
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(1);

} // namespace

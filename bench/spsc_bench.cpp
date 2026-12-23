// X1：自己写的 spsc_ring 对比 boost::lockfree::spsc_queue 和 mutex + std::deque。
// 传的是真正的消息类型 core::Msg。记录见 docs/perf/x1-spsc.md。
#include <benchmark/benchmark.h>

#include <boost/lockfree/spsc_queue.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include "quant/core/clock.hpp"
#include "quant/core/histogram.hpp"
#include "quant/core/idle.hpp"
#include "quant/core/msg.hpp"
#include "quant/core/spsc_ring.hpp"

using namespace quant::core;

namespace {

constexpr std::size_t kCapacity = 4096;

struct BoostQueue {
    boost::lockfree::spsc_queue<Msg, boost::lockfree::capacity<kCapacity>> q;
    bool try_push(const Msg& m) { return q.push(m); }
    bool try_pop(Msg& m) { return q.pop(m); }
};

struct MutexQueue {
    std::mutex mutex;
    std::deque<Msg> q;
    bool try_push(const Msg& m) {
        std::lock_guard lock(mutex);
        if (q.size() == kCapacity)
            return false;
        q.push_back(m);
        return true;
    }
    bool try_pop(Msg& m) {
        std::lock_guard lock(mutex);
        if (q.empty())
            return false;
        m = q.front();
        q.pop_front();
        return true;
    }
};

// 一头不停地塞，一头不停地取。
template <class Queue> void Throughput(benchmark::State& state) {
    constexpr std::int64_t kCount = 2'000'000;
    for (auto _ : state) {
        auto queue = std::make_unique<Queue>();
        std::thread producer([&] {
            Msg m = Bbo{};
            for (std::int64_t i = 0; i < kCount; ++i) {
                std::get<Bbo>(m).recv_ts = i;
                while (!queue->try_push(m))
                    cpu_relax();
            }
        });
        std::int64_t sum = 0;
        Msg m;
        for (std::int64_t i = 0; i < kCount; ++i) {
            while (!queue->try_pop(m))
                cpu_relax();
            sum += std::get<Bbo>(m).recv_ts;
        }
        producer.join();
        if (sum != kCount * (kCount - 1) / 2)
            state.SkipWithError("内容不对");
    }
    state.SetItemsProcessed(state.iterations() * kCount);
}

// 单跳延迟：生产方每 2 微秒放一条，带上放之前的时间；消费方忙等，取出来时减一下。
// 队列里基本只有一条，量的是一条消息从一个核到另一个核要多久，不含排队。
template <class Queue> void HopLatency(benchmark::State& state) {
    constexpr int kCount = 200'000;
    auto hist = std::make_unique<Histogram>();
    for (auto _ : state) {
        auto queue = std::make_unique<Queue>();
        std::thread producer([&] {
            Msg m = Bbo{};
            auto next = mono_now_ns();
            for (int i = 0; i < kCount; ++i) {
                next += 2'000;
                while (mono_now_ns() < next)
                    cpu_relax();
                std::get<Bbo>(m).recv_ts = mono_now_ns();
                while (!queue->try_push(m))
                    cpu_relax();
            }
        });
        Msg m;
        for (int i = 0; i < kCount; ++i) {
            while (!queue->try_pop(m))
                cpu_relax();
            hist->record(mono_now_ns() - std::get<Bbo>(m).recv_ts);
        }
        producer.join();
    }
    state.counters["p50_ns"] = static_cast<double>(hist->quantile(0.5));
    state.counters["p99_ns"] = static_cast<double>(hist->quantile(0.99));
    state.counters["p999_ns"] = static_cast<double>(hist->quantile(0.999));
    state.counters["max_ns"] = static_cast<double>(hist->max());
}

using Ring = spsc_ring<Msg, kCapacity>;
BENCHMARK(Throughput<Ring>)->UseRealTime()->Unit(benchmark::kMillisecond);
BENCHMARK(Throughput<BoostQueue>)->UseRealTime()->Unit(benchmark::kMillisecond);
BENCHMARK(Throughput<MutexQueue>)->UseRealTime()->Unit(benchmark::kMillisecond);
BENCHMARK(HopLatency<Ring>)->UseRealTime()->Unit(benchmark::kMillisecond)->Iterations(5);
BENCHMARK(HopLatency<BoostQueue>)->UseRealTime()->Unit(benchmark::kMillisecond)->Iterations(5);
BENCHMARK(HopLatency<MutexQueue>)->UseRealTime()->Unit(benchmark::kMillisecond)->Iterations(5);

} // namespace

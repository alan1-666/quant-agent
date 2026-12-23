// X1：自己写的 spsc_ring 对比 boost::lockfree::spsc_queue 和 mutex + std::deque。
// 传的是真正的消息类型 core::Msg。记录见 docs/perf/x1-spsc.md。
//
// 三组：
//   Throughput  一头不停塞、一头不停取。连着把 spsc_ring 的两个优化各自拿掉再量（TestRing）
//   RoundTrip   一条消息在两个线程之间来回传。整段只看两次表，不受时钟刻度限制
//   HopLatency  每 2 微秒放一条，看单跳延迟的分布。一条要走多久和时钟刻度差不多大，
//               中位数只能看个大概，主要看尾巴
#include <benchmark/benchmark.h>

#include <atomic>
#include <boost/lockfree/spsc_queue.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <variant>

#include "common.hpp"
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

// 和 spsc_ring 的写法一样，只是两个优化可以分别关掉，再数一数读了多少次对方的索引：
//   kSeparate：头尾索引各占一条缓存行。关掉就挤在同一条里
//   kCached：先看上次读到的旧值，按旧值不够用了才去读真的。关掉就每次都读
template <bool kSeparate, bool kCached> class TestRing {
public:
    bool try_push(const Msg& m) {
        const auto tail = s_.producer.index.load(std::memory_order_relaxed);
        if (!kCached || tail - s_.producer.seen == kCapacity) {
            s_.producer.seen = s_.consumer.index.load(std::memory_order_acquire);
            ++s_.producer.reads;
            if (tail - s_.producer.seen == kCapacity)
                return false;
        }
        slots_[tail & (kCapacity - 1)] = m;
        s_.producer.index.store(tail + 1, std::memory_order_release);
        return true;
    }
    bool try_pop(Msg& m) {
        const auto head = s_.consumer.index.load(std::memory_order_relaxed);
        if (!kCached || head == s_.consumer.seen) {
            s_.consumer.seen = s_.producer.index.load(std::memory_order_acquire);
            ++s_.consumer.reads;
            if (head == s_.consumer.seen)
                return false;
        }
        m = slots_[head & (kCapacity - 1)];
        s_.consumer.index.store(head + 1, std::memory_order_release);
        return true;
    }
    // 两边线程都结束之后才能看。
    std::uint64_t producer_reads() const { return s_.producer.reads; }
    std::uint64_t consumer_reads() const { return s_.consumer.reads; }

private:
    struct alignas(kSeparate ? kCacheLine : 8) Side {
        std::atomic<std::uint64_t> index{0};
        std::uint64_t seen{0}, reads{0};
    };
    struct alignas(kCacheLine) {
        Side producer, consumer;
    } s_;
    static_assert(kSeparate || 2 * sizeof(Side) <= 64); // 不隔开时要真的在同一条缓存行里
    std::unique_ptr<Msg[]> slots_ = std::make_unique<Msg[]>(kCapacity);
};

// 两个线程一共有多少时间真的在 CPU 上。都在自旋就是 100；睡过去等人叫醒的部分不算。
class CpuShare {
public:
    void report(benchmark::State& state) const {
        state.counters["cpu_pct"] = 100.0 * static_cast<double>(process_cpu_ns() - cpu_) /
                                    static_cast<double>(2 * (mono_now_ns() - wall_));
    }

private:
    std::int64_t cpu_ = process_cpu_ns(), wall_ = mono_now_ns();
};

// 一头不停地塞，一头不停地取。参数是消费方看到空的之后歇几下再看：
// 平时是 1；64 以上是专门的对照，逼它攒一批再取，看「攒批」本身值多少。
template <class Queue> void Throughput(benchmark::State& state) {
    constexpr std::int64_t kCount = 2'000'000;
    const auto rest = state.range(0);
    double producer_reads = 0, consumer_reads = 0;
    const auto switches = context_switches();
    const CpuShare cpu;
    for (auto _ : state) {
        pin_if_asked(false);
        auto queue = std::make_unique<Queue>();
        std::thread producer([&] {
            pin_if_asked(true);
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
                for (std::int64_t r = 0; r < rest; ++r)
                    cpu_relax();
            sum += std::get<Bbo>(m).recv_ts;
        }
        producer.join();
        if (sum != kCount * (kCount - 1) / 2)
            state.SkipWithError("内容不对");
        if constexpr (requires { queue->producer_reads(); }) {
            producer_reads += static_cast<double>(queue->producer_reads());
            consumer_reads += static_cast<double>(queue->consumer_reads());
        }
    }
    cpu.report(state);
    const auto total = static_cast<double>(state.iterations() * kCount);
    state.SetItemsProcessed(state.iterations() * kCount);
    state.counters["switches_per_1k"] =
        1e3 * static_cast<double>(context_switches() - switches) / total;
    if (producer_reads > 0) {
        // 每传一千条，两边各去读了多少次对方的索引（含读完发现还是空或满的）
        state.counters["producer_reads_per_1k"] = 1e3 * producer_reads / total;
        state.counters["consumer_reads_per_1k"] = 1e3 * consumer_reads / total;
    }
}

// 来回传：这边放一条，那边取出来马上放回来，收到了再放下一条。队列里永远最多一条。
// 每一跳都要等对方那条缓存行传过来，除不掉也攒不了批。
template <class Queue> void RoundTrip(benchmark::State& state) {
    // 锁那一行时快时慢，碰上慢的时候一趟要一百多微秒，少跑一些
    constexpr int kCount = std::is_same_v<Queue, MutexQueue> ? 10'000 : 300'000;
    constexpr int kWarm = kCount / 10;
    std::int64_t took = 0;
    const CpuShare cpu;
    for (auto _ : state) {
        pin_if_asked(true);
        auto there = std::make_unique<Queue>(), back = std::make_unique<Queue>();
        const auto pass = [](Queue& from, Msg& m) {
            while (!from.try_pop(m))
                cpu_relax();
        };
        std::thread echo([&] {
            pin_if_asked(false);
            Msg m;
            for (int i = 0; i < kWarm + kCount; ++i) {
                pass(*there, m);
                back->try_push(m); // 最多一条，不会满
            }
        });
        Msg m = Bbo{};
        std::int64_t begin = 0;
        for (int i = 0; i < kWarm + kCount; ++i) {
            if (i == kWarm)
                begin = mono_now_ns();
            there->try_push(m);
            pass(*back, m);
        }
        const std::int64_t t = mono_now_ns() - begin;
        echo.join();
        took += t;
        state.SetIterationTime(static_cast<double>(t) / 1e9);
    }
    cpu.report(state);
    state.counters["one_way_ns"] =
        static_cast<double>(took) / static_cast<double>(state.iterations()) / kCount / 2;
}

// 单跳延迟：生产方每 2 微秒放一条，带上放之前的时间；消费方忙等，取出来时减一下。
// 队列里基本只有一条，量的是一条消息从一个核到另一个核要多久，不含排队。
template <class Queue> void HopLatency(benchmark::State& state) {
    constexpr int kCount = 200'000;
    auto hist = std::make_unique<Histogram>();
    const CpuShare cpu;
    for (auto _ : state) {
        pin_if_asked(false);
        auto queue = std::make_unique<Queue>();
        std::thread producer([&] {
            pin_if_asked(true);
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
    cpu.report(state);
    state.counters["samples"] = static_cast<double>(hist->count());
    state.counters["p50_ns"] = static_cast<double>(hist->quantile(0.5));
    state.counters["p99_ns"] = static_cast<double>(hist->quantile(0.99));
    state.counters["p999_ns"] = static_cast<double>(hist->quantile(0.999));
    state.counters["max_ns"] = static_cast<double>(hist->max());
}

using Ring = spsc_ring<Msg, kCapacity>;
using AsIs = TestRing<true, true>; // 应该和 Ring 一样快，不一样说明计数影响了结果
using SameLine = TestRing<false, true>;
using NoCache = TestRing<true, false>;
using Neither = TestRing<false, false>;
#define FOR_ALL(bench, ...)                                                                        \
    BENCHMARK(bench<Ring>)->__VA_ARGS__;                                                           \
    BENCHMARK(bench<AsIs>)->__VA_ARGS__;                                                           \
    BENCHMARK(bench<SameLine>)->__VA_ARGS__;                                                       \
    BENCHMARK(bench<NoCache>)->__VA_ARGS__;                                                        \
    BENCHMARK(bench<Neither>)->__VA_ARGS__;                                                        \
    BENCHMARK(bench<BoostQueue>)->__VA_ARGS__;                                                     \
    BENCHMARK(bench<MutexQueue>)->__VA_ARGS__
FOR_ALL(Throughput, Arg(1)->UseRealTime()->Unit(benchmark::kMillisecond)->Iterations(10));
BENCHMARK(Throughput<AsIs>)
    ->Arg(64)
    ->Arg(512)
    ->Arg(4096)
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(10);
FOR_ALL(RoundTrip, UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(5));
FOR_ALL(HopLatency, UseRealTime()->Unit(benchmark::kMillisecond)->Iterations(5));

} // namespace

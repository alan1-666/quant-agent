#pragma once

// 单生产者单消费者的环形队列（架构文档 §2.1）。
//
// 只能有一个线程调 try_push，一个线程调 try_pop。两边都不加锁、不阻塞、不分配内存。
// 满了返回 false，怎么办由调用方定：发往 recorder 的丢掉并计数，其余的让进程退出。
//
// 为什么快：
//   头尾索引各占一条缓存行，两个核不会因为改「邻居」而互相作废对方的缓存（伪共享）。
//   双方各存一份对方索引的旧值，只有按旧值看是满（空）的才去读真的那份。
//   队列不满不空时，两边基本只碰自己的缓存行。

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace quant::core {

// x86 的缓存行是 64 字节，但会成对预取；苹果的 arm64 是 128 字节。都按 128 隔开。
// 不用 std::hardware_destructive_interference_size：它随编译选项变，libc++ 也没有实现全。
inline constexpr std::size_t kCacheLine = 128;

template <class T, std::size_t N> class spsc_ring {
    static_assert(std::has_single_bit(N), "容量必须是 2 的幂");
    static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>);

public:
    spsc_ring() : slots_(std::make_unique<T[]>(N)) {}
    spsc_ring(const spsc_ring&) = delete;
    spsc_ring& operator=(const spsc_ring&) = delete;

    bool try_push(const T& value) {
        const auto tail = producer_.tail.load(std::memory_order_relaxed); // 只有自己写
        if (tail - producer_.head_seen == N) {
            // acquire：看到消费方的新 head，就保证它已经把那个格子读完了，可以覆盖
            producer_.head_seen = consumer_.head.load(std::memory_order_acquire);
            if (tail - producer_.head_seen == N)
                return false;
        }
        slots_[tail & (N - 1)] = value;
        // release：消费方看到新 tail 时，格子的内容一定已经写好
        producer_.tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    bool try_pop(T& out) {
        const auto head = consumer_.head.load(std::memory_order_relaxed);
        if (head == consumer_.tail_seen) {
            consumer_.tail_seen = producer_.tail.load(std::memory_order_acquire);
            if (head == consumer_.tail_seen)
                return false;
        }
        out = slots_[head & (N - 1)];
        consumer_.head.store(head + 1, std::memory_order_release);
        return true;
    }

private:
    // 索引只增不减，取下标时才按 N 取余，所以「满」和「空」不会混淆。64 位不会用完。
    struct alignas(kCacheLine) Producer {
        std::atomic<std::uint64_t> tail{0};
        std::uint64_t head_seen{0};
    };
    struct alignas(kCacheLine) Consumer {
        std::atomic<std::uint64_t> head{0};
        std::uint64_t tail_seen{0};
    };
    Producer producer_;
    Consumer consumer_;
    std::unique_ptr<T[]> slots_; // 构造后不变；放在堆上，容量大时不会撑爆栈
};

} // namespace quant::core

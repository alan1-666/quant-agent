#pragma once

// 变长记录的单生产者单消费者字节环：io 线程把收到的原始帧交给 recorder 用。
//
// 每条记录是 16 字节的头（长度、连接号、收到时间）加原始字节，首尾相接，可以跨过环的末尾。
// 线程约定和内存序同 spsc_ring。放不下返回 false、一个字节都不写，由调用方计数丢弃。

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

#include "quant/core/spsc_ring.hpp"

namespace quant::core {

class byte_ring {
public:
    // capacity 是字节数，必须是 2 的幂。比 capacity - 16 还长的帧永远放不下。
    explicit byte_ring(std::size_t capacity) : mask_(capacity - 1) {
        if (!std::has_single_bit(capacity) || capacity <= sizeof(Header))
            throw std::invalid_argument("byte_ring 的容量必须是 2 的幂，且大于 16");
        bytes_ = std::make_unique<char[]>(capacity);
    }
    byte_ring(const byte_ring&) = delete;
    byte_ring& operator=(const byte_ring&) = delete;

    bool try_push(std::int64_t recv_ts, std::uint32_t conn, std::span<const char> frame) {
        // 先单独挡住超长的：长度要存进 32 位，下面的加法也不能溢出
        if (frame.size() > mask_ || frame.size() > std::numeric_limits<std::uint32_t>::max())
            return false;
        const std::uint64_t need = sizeof(Header) + frame.size();
        const auto tail = producer_.tail.load(std::memory_order_relaxed);
        const auto fits = [&] { return tail - producer_.head_seen + need <= mask_ + 1; };
        if (!fits()) {
            producer_.head_seen = consumer_.head.load(std::memory_order_acquire);
            if (!fits())
                return false;
        }
        const Header h{static_cast<std::uint32_t>(frame.size()), conn, recv_ts};
        copy_in(tail, reinterpret_cast<const char*>(&h), sizeof h);
        copy_in(tail + sizeof h, frame.data(), frame.size());
        producer_.tail.store(tail + need, std::memory_order_release);
        return true;
    }

    // frame 会被改成这条记录的长度；反复用同一个 vector，稳定后就不再分配内存。
    bool try_pop(std::int64_t& recv_ts, std::uint32_t& conn, std::vector<char>& frame) {
        const auto head = consumer_.head.load(std::memory_order_relaxed);
        if (head == consumer_.tail_seen) {
            consumer_.tail_seen = producer_.tail.load(std::memory_order_acquire);
            if (head == consumer_.tail_seen)
                return false;
        }
        // tail 总是整条整条地往前走，所以不空就至少有完整的一条
        Header h;
        copy_out(head, reinterpret_cast<char*>(&h), sizeof h);
        frame.resize(h.len);
        copy_out(head + sizeof h, frame.data(), h.len);
        recv_ts = h.recv_ts;
        conn = h.conn;
        consumer_.head.store(head + sizeof h + h.len, std::memory_order_release);
        return true;
    }

private:
    struct Header {
        std::uint32_t len;
        std::uint32_t conn;
        std::int64_t recv_ts;
    };
    static_assert(sizeof(Header) == 16);

    // 跨过末尾时分两段拷。n 为 0 时 src 可能是空指针，不能交给 memcpy。
    void copy_in(std::uint64_t pos, const char* src, std::size_t n) {
        const std::size_t at = pos & mask_, first = std::min(n, mask_ + 1 - at);
        if (first > 0)
            std::memcpy(bytes_.get() + at, src, first);
        if (n > first)
            std::memcpy(bytes_.get(), src + first, n - first);
    }
    void copy_out(std::uint64_t pos, char* dst, std::size_t n) const {
        const std::size_t at = pos & mask_, first = std::min(n, mask_ + 1 - at);
        if (first > 0)
            std::memcpy(dst, bytes_.get() + at, first);
        if (n > first)
            std::memcpy(dst + first, bytes_.get(), n - first);
    }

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
    std::unique_ptr<char[]> bytes_;
    std::size_t mask_;
};

} // namespace quant::core

#include "quant/core/byte_ring.hpp"
#include "quant/core/msg.hpp"
#include "quant/core/spsc_ring.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <gtest/gtest.h>
#include <memory>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace quant::core;

namespace {

TEST(SpscRing, FullEmptyAndWrapAround) {
    spsc_ring<int, 4> ring;
    int out = -1;
    EXPECT_FALSE(ring.try_pop(out));
    EXPECT_EQ(out, -1); // 空的时候不动 out
    int next_in = 0, next_out = 0;
    // 每轮进 4 个出 4 个再错开 1 个，下标把每个位置都绕到
    for (int round = 0; round < 100; ++round) {
        while (ring.try_push(next_in))
            ++next_in;
        EXPECT_EQ(next_in - next_out, 4); // 满了正好是 4 个，不浪费一格
        for (int i = 0; i < 1 + round % 4; ++i) {
            ASSERT_TRUE(ring.try_pop(out));
            EXPECT_EQ(out, next_out++);
        }
    }
    while (ring.try_pop(out))
        EXPECT_EQ(out, next_out++);
    EXPECT_EQ(next_in, next_out);
}

TEST(SpscRing, CapacityOne) {
    spsc_ring<int, 1> ring;
    int out = 0;
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(ring.try_push(i));
        EXPECT_FALSE(ring.try_push(99));
        ASSERT_TRUE(ring.try_pop(out));
        EXPECT_EQ(out, i);
        EXPECT_FALSE(ring.try_pop(out));
    }
}

// 让 TSan 查得到内存序的错。实测 Mac 上的 TSan 看不见结构体拷贝（memcpy）里的竞争，
// 只看得见普通整数的读写，所以光靠环里的内容查不出来。
// 做法：生产方放入第 i 条之前写 cells[i % 512]，消费方取出第 i 条之后读它。这个数组没有任何保护，
// 全靠环的 release / acquire 保证先后；哪一个写弱了，这里就是一处数据竞争。
// 512 比环里最多能放的 256 条大一倍，所以正确的环不会让两边同时碰同一格。
struct Carried {
    std::array<std::uint64_t, 512> cells{};
    void put(std::uint64_t i) { cells[i % cells.size()] = i; }
    bool check(std::uint64_t i) const { return cells[i % cells.size()] == i; }
};

// 一千万个元素穿过一个很小的环，逼它频繁地满和空。每个元素几个字段互相能核对，
// 读到写了一半的格子就会对不上。
TEST(SpscRing, StressKeepsOrderAndContent) {
    struct Item {
        std::uint64_t seq, a, b, c;
    };
    constexpr std::uint64_t kCount = 10'000'000;
    spsc_ring<Item, 256> ring;
    Carried carried;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            carried.put(i);
            const Item item{i, i * 0x9e3779b97f4a7c15u, ~i, i ^ 0x5555u};
            while (!ring.try_push(item))
                std::this_thread::yield();
        }
    });
    std::uint64_t bad = 0;
    Item item;
    for (std::uint64_t i = 0; i < kCount; ++i) {
        while (!ring.try_pop(item))
            std::this_thread::yield();
        bad += item.seq != i || item.a != i * 0x9e3779b97f4a7c15u || item.b != ~i ||
               item.c != (i ^ 0x5555u) || !carried.check(i);
    }
    producer.join();
    EXPECT_EQ(bad, 0u);
    EXPECT_FALSE(ring.try_pop(item));
}

// 队列里真正放的类型。
TEST(SpscRing, CarriesMessages) {
    auto ring = std::make_unique<spsc_ring<Msg, 1024>>();
    ASSERT_TRUE(ring->try_push(Tick{42}));
    ASSERT_TRUE(ring->try_push(Funding{.recv_ts = 7, .rate = -5}));
    Msg out;
    ASSERT_TRUE(ring->try_pop(out));
    EXPECT_EQ(std::get<Tick>(out).now_ns, 42);
    ASSERT_TRUE(ring->try_pop(out));
    EXPECT_EQ(std::get<Funding>(out).rate, -5);
}

TEST(ByteRing, RejectsBadCapacity) {
    for (std::size_t bad : {0u, 1u, 16u, 100u})
        EXPECT_THROW(byte_ring{bad}, std::invalid_argument) << bad;
}

TEST(ByteRing, FillsToTheLastByteAndRefusesTheNext) {
    byte_ring ring(64);
    const std::vector<char> frame(48, 'x'); // 16 字节头 + 48 = 64
    std::vector<char> out;
    std::int64_t ts;
    std::uint32_t conn;
    EXPECT_FALSE(ring.try_push(1, 2, std::vector<char>(49)));
    EXPECT_FALSE(ring.try_pop(ts, conn, out)); // 被拒绝的什么都没留下
    ASSERT_TRUE(ring.try_push(1, 2, frame));
    EXPECT_FALSE(ring.try_push(3, 4, {}));
    ASSERT_TRUE(ring.try_pop(ts, conn, out));
    EXPECT_EQ(ts, 1);
    EXPECT_EQ(conn, 2u);
    EXPECT_EQ(out, frame);
    ASSERT_TRUE(ring.try_push(3, 4, {})); // 空帧也是一条记录
    ASSERT_TRUE(ring.try_pop(ts, conn, out));
    EXPECT_EQ(ts, 3);
    EXPECT_TRUE(out.empty());
}

// 和 std::deque 对照：随机进出，长度从 0 到放不下，头和内容都会跨过末尾。
TEST(ByteRing, MatchesADequeUnderRandomUse) {
    struct Record {
        std::int64_t ts;
        std::uint32_t conn;
        std::vector<char> bytes;
    };
    constexpr std::size_t kCapacity = 256;
    byte_ring ring(kCapacity);
    std::deque<Record> model;
    std::size_t used = 0;
    std::mt19937 rng(1);
    std::vector<char> out;
    for (int step = 0; step < 200'000; ++step) {
        if (rng() % 2 == 0) {
            Record r{static_cast<std::int64_t>(rng()), static_cast<std::uint32_t>(rng()), {}};
            r.bytes.resize(rng() % 260);
            for (auto& c : r.bytes)
                c = static_cast<char>(rng());
            const bool fits = used + 16 + r.bytes.size() <= kCapacity;
            ASSERT_EQ(ring.try_push(r.ts, r.conn, r.bytes), fits);
            if (fits) {
                used += 16 + r.bytes.size();
                model.push_back(std::move(r));
            }
        } else {
            std::int64_t ts;
            std::uint32_t conn;
            ASSERT_EQ(ring.try_pop(ts, conn, out), !model.empty());
            if (model.empty())
                continue;
            ASSERT_EQ(ts, model.front().ts);
            ASSERT_EQ(conn, model.front().conn);
            ASSERT_EQ(out, model.front().bytes);
            used -= 16 + out.size();
            model.pop_front();
        }
    }
}

TEST(ByteRing, StressKeepsOrderAndContent) {
    constexpr std::uint32_t kCount = 10'000'000;
    byte_ring ring(4096); // 每条至少 16 字节，最多放 256 条
    Carried carried;
    // 内容由序号决定，消费方能独立算出来核对
    const auto length = [](std::uint32_t i) { return (i * 7u) % 17u; };
    std::thread producer([&] {
        std::array<char, 17> bytes;
        for (std::uint32_t i = 0; i < kCount; ++i) {
            carried.put(i);
            bytes.fill(static_cast<char>(i));
            while (!ring.try_push(i, ~i, std::span<const char>(bytes.data(), length(i))))
                std::this_thread::yield();
        }
    });
    std::uint64_t bad = 0;
    std::vector<char> out;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        std::int64_t ts;
        std::uint32_t conn;
        while (!ring.try_pop(ts, conn, out))
            std::this_thread::yield();
        bool ok = ts == i && conn == ~i && out.size() == length(i) && carried.check(i);
        for (char c : out)
            ok = ok && c == static_cast<char>(i);
        bad += !ok;
    }
    producer.join();
    EXPECT_EQ(bad, 0u);
}

} // namespace

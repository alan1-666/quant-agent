#pragma once

// L2 盘口（练习项 X3，数据只录制，不进交易决策）。三种存法，接口相同，结果必须一致：
//
//   MapBook     std::map。增删都是 O(log n)，但每档一个节点，散在堆上
//   VectorBook  有序数组，最优价放在末尾。查找是二分；盘口变化集中在最优价附近，要挪动的元素很少
//   LadderBook  按价格当下标的数组。增删改 O(1)，代价是占内存，最优档没了要往下找下一个
//
// 接口（价格和数量都是 raw）：
//   set(side, price, qty)  把这一档改成 qty；0 就是删掉，删不存在的档不算错（官方说明里写了会发生）
//   best(side)             最优档，没有就是空
//   top(side, n, out)      从最优开始的 n 档，覆盖写进 out
//   size(side)、clear()
// 买盘是 Side::Buy，卖盘是 Side::Sell。

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "quant/core/order.hpp"

namespace quant::md {

struct Level {
    std::int64_t price{};
    std::int64_t qty{};
    friend bool operator==(const Level&, const Level&) = default;
};

// 买盘价格越高越优，卖盘越低越优。把买价取负，两边就都是「越小越优」，不用写两遍。
constexpr std::int64_t book_key(core::Side side, std::int64_t price) {
    return side == core::Side::Buy ? -price : price;
}

class MapBook {
public:
    void set(core::Side side, std::int64_t price, std::int64_t qty);
    std::optional<Level> best(core::Side side) const;
    void top(core::Side side, std::size_t n, std::vector<Level>& out) const;
    std::size_t size(core::Side side) const { return at(side).size(); }
    void clear();

private:
    using Levels = std::map<std::int64_t, std::int64_t>; // book_key → 数量
    const Levels& at(core::Side side) const { return sides_[static_cast<std::size_t>(side)]; }
    std::array<Levels, 2> sides_;
};

class VectorBook {
public:
    void set(core::Side side, std::int64_t price, std::int64_t qty);
    std::optional<Level> best(core::Side side) const;
    void top(core::Side side, std::size_t n, std::vector<Level>& out) const;
    std::size_t size(core::Side side) const { return at(side).size(); }
    void clear();

private:
    using Levels = std::vector<Level>; // 按 book_key 从大到小，最优在末尾
    const Levels& at(core::Side side) const { return sides_[static_cast<std::size_t>(side)]; }
    std::array<Levels, 2> sides_;
};

class LadderBook {
public:
    // tick 是最小价格变动。价格不是正数或者不是它的整数倍，set 抛 std::invalid_argument。
    explicit LadderBook(std::int64_t tick);
    // 数组不够长就扩。一边超过 kMaxSlots 格（1600 万格，128 MB）抛 std::length_error：
    // 那说明价格跨度太大，这种品种不适合用这个结构。
    void set(core::Side side, std::int64_t price, std::int64_t qty);
    std::optional<Level> best(core::Side side) const;
    void top(core::Side side, std::size_t n, std::vector<Level>& out) const;
    std::size_t size(core::Side side) const { return at(side).count; }
    void clear();

    static constexpr std::int64_t kMaxSlots = 1 << 24;

private:
    struct Ladder {
        std::vector<std::int64_t> qty; // qty[i] 是 book_key / tick == base + i 那一档的数量
        std::int64_t base = 0;
        std::size_t count = 0; // 不为 0 的档数
        std::size_t best = 0;  // count > 0 时，最优档的下标
    };
    const Ladder& at(core::Side side) const { return sides_[static_cast<std::size_t>(side)]; }
    static void cover(Ladder& l, std::int64_t slot);
    std::array<Ladder, 2> sides_;
    std::int64_t tick_;
};

} // namespace quant::md

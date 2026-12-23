#include "quant/md/book.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace quant::md {

using core::Side;

// ---- std::map ----

void MapBook::set(Side side, std::int64_t price, std::int64_t qty) {
    auto& levels = sides_[static_cast<std::size_t>(side)];
    if (qty == 0)
        levels.erase(book_key(side, price));
    else
        levels[book_key(side, price)] = qty;
}

std::optional<Level> MapBook::best(Side side) const {
    const auto& levels = at(side);
    if (levels.empty())
        return std::nullopt;
    const auto& [key, qty] = *levels.begin();
    return Level{book_key(side, key), qty}; // 取负两次就还原了
}

void MapBook::top(Side side, std::size_t n, std::vector<Level>& out) const {
    out.clear();
    for (const auto& [key, qty] : at(side)) {
        if (out.size() == n)
            break;
        out.push_back({book_key(side, key), qty});
    }
}

void MapBook::clear() {
    for (auto& levels : sides_)
        levels.clear();
}

// ---- 有序数组 ----

void VectorBook::set(Side side, std::int64_t price, std::int64_t qty) {
    auto& levels = sides_[static_cast<std::size_t>(side)];
    const std::int64_t key = book_key(side, price);
    const auto it =
        std::lower_bound(levels.begin(), levels.end(), key, [side](const Level& l, std::int64_t k) {
            return book_key(side, l.price) > k;
        });
    const bool found = it != levels.end() && it->price == price;
    if (qty == 0) {
        if (found)
            levels.erase(it);
    } else if (found) {
        it->qty = qty;
    } else {
        levels.insert(it, {price, qty});
    }
}

std::optional<Level> VectorBook::best(Side side) const {
    const auto& levels = at(side);
    return levels.empty() ? std::nullopt : std::optional(levels.back());
}

void VectorBook::top(Side side, std::size_t n, std::vector<Level>& out) const {
    const auto& levels = at(side);
    out.assign(levels.rbegin(),
               levels.rbegin() + static_cast<std::ptrdiff_t>(std::min(n, levels.size())));
}

void VectorBook::clear() {
    for (auto& levels : sides_)
        levels.clear();
}

// ---- 按价格下标的数组 ----

LadderBook::LadderBook(std::int64_t tick) : tick_(tick) {
    if (tick <= 0)
        throw std::invalid_argument("最小价格变动必须是正数");
}

void LadderBook::set(Side side, std::int64_t price, std::int64_t qty) {
    // 上限只是为了下面算下标时不溢出，真实价格离它很远
    if (price <= 0 || price > std::numeric_limits<std::int64_t>::max() / 2 || price % tick_ != 0)
        throw std::invalid_argument("价格 " + std::to_string(price) + " 不合法，或者不是 " +
                                    std::to_string(tick_) + " 的整数倍");
    auto& l = sides_[static_cast<std::size_t>(side)];
    const std::int64_t slot = book_key(side, price) / tick_;
    if (qty == 0) {
        // 不在数组范围里的本来就没有，不为了删它去扩数组
        if (slot < l.base || slot >= l.base + static_cast<std::int64_t>(l.qty.size()))
            return;
        const auto i = static_cast<std::size_t>(slot - l.base);
        if (l.qty[i] == 0)
            return;
        l.qty[i] = 0;
        --l.count;
        // ponytail: 最优档被删时逐格往后找。盘口很稀疏时会慢，到时候加一层位图
        if (l.count > 0 && i == l.best)
            while (l.qty[l.best] == 0)
                ++l.best;
        return;
    }
    cover(l, slot);
    const auto i = static_cast<std::size_t>(slot - l.base);
    if (l.qty[i] == 0) {
        l.best = l.count == 0 ? i : std::min(l.best, i);
        ++l.count;
    }
    l.qty[i] = qty;
}

// 让数组包住 slot。朝需要的方向多留一倍，免得价格慢慢移动时每次都重新分配。
void LadderBook::cover(Ladder& l, std::int64_t slot) {
    auto size = static_cast<std::int64_t>(l.qty.size());
    if (size > 0 && slot >= l.base && slot < l.base + size)
        return;
    if (l.count == 0)
        size = 0; // 旧数组是空的，不用迁就它的范围
    const std::int64_t slack = std::max<std::int64_t>(size, 1024);
    std::int64_t from = size == 0 ? slot - slack : std::min(l.base, slot);
    std::int64_t to = size == 0 ? slot + slack : std::max(l.base + size, slot + 1);
    if (to - from > kMaxSlots)
        throw std::length_error("盘口价格跨度太大，" + std::to_string(to - from) + " 格");
    if (size > 0 && slot < l.base)
        from = std::max(from - slack, to - kMaxSlots);
    else if (size > 0)
        to = std::min(to + slack, from + kMaxSlots);
    std::vector<std::int64_t> grown(static_cast<std::size_t>(to - from));
    const std::int64_t shift = l.base - from;
    if (size > 0) {
        std::copy(l.qty.begin(), l.qty.end(), grown.begin() + shift);
        l.best += static_cast<std::size_t>(shift);
    }
    l.qty = std::move(grown);
    l.base = from;
}

std::optional<Level> LadderBook::best(Side side) const {
    const auto& l = at(side);
    if (l.count == 0)
        return std::nullopt;
    const std::int64_t key = (l.base + static_cast<std::int64_t>(l.best)) * tick_;
    return Level{book_key(side, key), l.qty[l.best]};
}

void LadderBook::top(Side side, std::size_t n, std::vector<Level>& out) const {
    out.clear();
    const auto& l = at(side);
    const std::size_t want = std::min(n, l.count);
    for (std::size_t i = l.best; out.size() < want; ++i)
        if (l.qty[i] != 0)
            out.push_back(
                {book_key(side, (l.base + static_cast<std::int64_t>(i)) * tick_), l.qty[i]});
}

// 连数组一起放掉：重新同步时价格可能已经走远了，旧的范围没有用。
void LadderBook::clear() {
    sides_ = {};
}

} // namespace quant::md

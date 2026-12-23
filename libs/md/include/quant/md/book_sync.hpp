#pragma once

// 按币安 U 本位的官方流程，用「一份快照 + 连续的增量」维护本地盘口
// （官方文档：How to manage a local order book correctly，USDⓈ-M Futures）。
//
//   1. 先订阅增量，收到的都存着，同时去取快照（REST /fapi/v1/depth）。
//   2. 丢掉 u < 快照 lastUpdateId 的增量。
//   3. 用上的第一条必须满足 U ≤ lastUpdateId ≤ u，否则说明快照和增量之间断了。
//   4. 之后每一条的 pu 必须等于上一条的 u，否则就是丢了消息，回到第 1 步重来。
//   5. 增量里是这一档的绝对数量，不是变化量；0 就是删掉这一档。
//
// 这里只管逻辑：取快照、限频排队由调用方做。看到 state() 是 NeedSnapshot 就去取一份。
// Book 是 book.hpp 里三种之一。抛出异常后盘口可能只改了一半，调用方要调 reset 重来。

#include <cstddef>
#include <cstdint>
#include <deque>
#include <ranges>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "quant/core/order.hpp"
#include "quant/md/book.hpp"

namespace quant::md {

struct DepthSnapshot {
    std::int64_t last_update_id{};
    std::span<const Level> bids, asks;
};

struct DepthUpdate {
    std::int64_t first_id{}; // U
    std::int64_t last_id{};  // u
    std::int64_t prev_id{};  // pu
    std::span<const Level> bids, asks;
};

template <class Book> class BookSync {
public:
    enum class State {
        NeedSnapshot,   // 盘口不可用，等快照
        AwaitingUpdate, // 快照放进去了，还没等到能接上它的第一条增量
        Synced,
    };

    explicit BookSync(Book book = Book{}) : book_(std::move(book)) {}

    // 只有 state() 是 Synced 时内容才可信。
    const Book& book() const { return book_; }
    State state() const { return state_; }
    std::uint64_t gaps() const { return gaps_; } // 同步之后又断了几次

    // 断线重连时调：之前的增量和盘口都作废。
    void reset() {
        pending_.clear();
        lose_sync();
    }

    State on_update(const DepthUpdate& u) {
        if (state_ == State::NeedSnapshot) {
            keep(u);
        } else if (!apply(u)) {
            gaps_ += state_ == State::Synced;
            lose_sync();
            keep(u); // 这一条没有问题，是它前面的丢了，下一份快照要从它接起
        }
        return state_;
    }

    // 用不上的快照直接忽略：已经同步时盘口靠连续的增量维护，不需要快照（比如重复请求了两次，
    // 后一份晚到，往往比盘口还旧）；等第一条增量时，不比手里这份新的也不要，否则中间的增量
    // 已经丢掉了，接不回来。想强制重新对一遍，先调 reset。
    State on_snapshot(const DepthSnapshot& s) {
        if (state_ == State::Synced ||
            (state_ == State::AwaitingUpdate && s.last_update_id <= last_id_))
            return state_;
        book_.clear();
        // 快照从最优档往外排。倒着装，有序数组每次都是往末尾加，不用把前面装好的往后挪
        set_all(core::Side::Buy, s.bids | std::views::reverse);
        set_all(core::Side::Sell, s.asks | std::views::reverse);
        last_id_ = s.last_update_id;
        state_ = State::AwaitingUpdate;
        while (!pending_.empty()) {
            const auto& p = pending_.front();
            if (!apply({p.first_id, p.last_id, p.prev_id, p.bids, p.asks})) {
                // 快照太旧，或者存着的增量自己就断了。接不上的这条和后面的留着，等更新的快照
                lose_sync();
                break;
            }
            pending_.pop_front();
        }
        return state_;
    }

    // 快照迟迟不来时最多存这么多条，再多就丢最旧的。丢掉的由第 3 步发现，不会悄悄出错。
    static constexpr std::size_t kMaxPending = 10'000;

private:
    struct Pending {
        std::int64_t first_id, last_id, prev_id;
        std::vector<Level> bids, asks;
    };

    void keep(const DepthUpdate& u) {
        if (pending_.size() == kMaxPending)
            pending_.pop_front();
        pending_.push_back({u.first_id,
                            u.last_id,
                            u.prev_id,
                            {u.bids.begin(), u.bids.end()},
                            {u.asks.begin(), u.asks.end()}});
    }

    void lose_sync() {
        book_.clear();
        state_ = State::NeedSnapshot;
    }

    // 返回 false：接不上，盘口没有动。
    bool apply(const DepthUpdate& u) {
        if (state_ == State::AwaitingUpdate) {
            if (u.last_id < last_id_)
                return true; // 快照里已经包含了
            if (u.first_id > last_id_)
                return false;
        } else if (u.prev_id != last_id_) {
            return false;
        }
        set_all(core::Side::Buy, u.bids);
        set_all(core::Side::Sell, u.asks);
        last_id_ = u.last_id;
        state_ = State::Synced;
        return true;
    }

    void set_all(core::Side side, const auto& levels) {
        for (const Level& l : levels) {
            if (l.price <= 0 || l.qty < 0)
                throw std::invalid_argument("盘口里有不合法的价格或数量");
            book_.set(side, l.price, l.qty);
        }
    }

    Book book_;
    State state_ = State::NeedSnapshot;
    std::int64_t last_id_ = 0; // 盘口现在对应到哪个更新号
    std::uint64_t gaps_ = 0;
    std::deque<Pending> pending_;
};

} // namespace quant::md

#include "quant/md/book.hpp"
#include "quant/md/book_sync.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <stdexcept>
#include <type_traits>
#include <vector>

using namespace quant::md;
using quant::core::Side;

namespace {

constexpr std::int64_t kTick = 10;

template <class Book> Book make_book() {
    if constexpr (std::is_same_v<Book, LadderBook>)
        return LadderBook(kTick);
    else
        return Book{};
}

template <class Book> class BookTest : public ::testing::Test {};
using Books = ::testing::Types<MapBook, VectorBook, LadderBook>;
TYPED_TEST_SUITE(BookTest, Books);

// 手算的小例子：两边的排序方向、改、删、删不存在的。
TYPED_TEST(BookTest, HandWorkedExample) {
    auto b = make_book<TypeParam>();
    EXPECT_FALSE(b.best(Side::Buy));
    b.set(Side::Buy, 1000, 5);
    b.set(Side::Buy, 990, 6);
    b.set(Side::Buy, 1010, 7);
    b.set(Side::Sell, 1030, 1);
    b.set(Side::Sell, 1020, 2);
    b.set(Side::Sell, 5000, 3);
    EXPECT_EQ(b.best(Side::Buy), (Level{1010, 7}));
    EXPECT_EQ(b.best(Side::Sell), (Level{1020, 2}));
    std::vector<Level> out;
    b.top(Side::Buy, 2, out);
    EXPECT_EQ(out, (std::vector<Level>{{1010, 7}, {1000, 5}}));
    b.top(Side::Sell, 10, out);
    EXPECT_EQ(out, (std::vector<Level>{{1020, 2}, {1030, 1}, {5000, 3}}));
    b.set(Side::Buy, 1010, 0);
    b.set(Side::Buy, 500, 0); // 没有这一档
    b.set(Side::Buy, 990, 60);
    EXPECT_EQ(b.best(Side::Buy), (Level{1000, 5}));
    EXPECT_EQ(b.size(Side::Buy), 2u);
    b.set(Side::Sell, 1020, 0);
    b.set(Side::Sell, 1030, 0);
    EXPECT_EQ(b.best(Side::Sell), (Level{5000, 3})); // 中间空了一大段
    b.set(Side::Sell, 5000, 0);
    EXPECT_FALSE(b.best(Side::Sell));
    b.clear();
    b.top(Side::Buy, 5, out);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(b.size(Side::Buy), 0u);
}

TEST(LadderBook, RejectsWhatItCannotHold) {
    EXPECT_THROW(LadderBook{0}, std::invalid_argument);
    LadderBook b(kTick);
    EXPECT_THROW(b.set(Side::Buy, 1005, 1), std::invalid_argument);
    EXPECT_THROW(b.set(Side::Buy, 0, 1), std::invalid_argument);
    EXPECT_THROW(b.set(Side::Buy, INT64_MAX / kTick * kTick, 1), std::invalid_argument);
    b.set(Side::Buy, 1000, 1);
    EXPECT_THROW(b.set(Side::Buy, LadderBook::kMaxSlots * 2 * kTick, 1), std::length_error);
    EXPECT_EQ(b.best(Side::Buy), (Level{1000, 1})); // 拒绝之后原来的还在
    b.set(Side::Buy, 1000, 0);
    b.set(Side::Buy, LadderBook::kMaxSlots * 2 * kTick, 1); // 清空后可以换到很远的地方
    EXPECT_EQ(b.best(Side::Buy), (Level{LadderBook::kMaxSlots * 2 * kTick, 1}));
}

// 价格大步乱走，数组要朝两边反复扩、搬旧数据。用 std::map 当标准答案。
TEST(LadderBook, MatchesTheMapWhileGrowingBothWays) {
    std::mt19937 rng(5);
    LadderBook ladder(kTick);
    MapBook map;
    std::int64_t mid = 1'000'000; // 单位是格
    std::vector<Level> x, y;
    for (int step = 0; step < 30'000; ++step) {
        mid += static_cast<std::int64_t>(rng() % 601) - 300;
        const Side side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
        Level l{(mid + static_cast<std::int64_t>(rng() % 401) - 200) * kTick,
                static_cast<std::int64_t>(rng() % 1000)};
        if (const auto best = map.best(side); best && rng() % 3 == 0)
            l = {best->price, 0}; // 删掉最优档，要往后找下一个
        ladder.set(side, l.price, l.qty);
        map.set(side, l.price, l.qty);
        for (Side s : {Side::Buy, Side::Sell}) {
            ASSERT_EQ(ladder.best(s), map.best(s)) << step;
            ASSERT_EQ(ladder.size(s), map.size(s)) << step;
            if (step % 100 == 0) {
                ladder.top(s, map.size(s), x);
                map.top(s, map.size(s), y);
                ASSERT_EQ(x, y) << step;
            }
        }
    }
    EXPECT_GT(map.size(Side::Buy), 1000u);
    EXPECT_GT(map.size(Side::Sell), 1000u);
}

// ---- 同步 ----

using SyncStates = BookSync<MapBook>::State;

struct Update {
    std::int64_t U, u, pu;
    std::vector<Level> bids, asks;
    operator DepthUpdate() const { return {U, u, pu, bids, asks}; }
};

TYPED_TEST(BookTest, SyncFollowsTheOfficialSteps) {
    using Sync = BookSync<TypeParam>;
    using S = typename Sync::State;
    Sync sync(make_book<TypeParam>());
    // 快照还没到，先存着。号码：90-95、96-105、106-110
    EXPECT_EQ(sync.on_update(Update{90, 95, 89, {{1000, 111}}, {}}), S::NeedSnapshot);
    EXPECT_EQ(sync.on_update(Update{96, 105, 95, {{1000, 9}}, {{1020, 0}}}), S::NeedSnapshot);
    EXPECT_EQ(sync.on_update(Update{106, 110, 105, {}, {{1040, 4}}}), S::NeedSnapshot);
    // 快照对应 100：第一条太旧要丢，第二条跨过 100，第三条接着第二条
    const std::vector<Level> bids{{1000, 5}, {990, 6}}, asks{{1020, 2}, {1030, 3}};
    EXPECT_EQ(sync.on_snapshot({100, bids, asks}), S::Synced);
    EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, 9})); // 111 不能生效
    std::vector<Level> out;
    sync.book().top(Side::Sell, 9, out);
    EXPECT_EQ(out, (std::vector<Level>{{1030, 3}, {1040, 4}}));
    // 丢了一条：pu 对不上
    EXPECT_EQ(sync.on_update(Update{121, 125, 120, {{1000, 1}}, {}}), S::NeedSnapshot);
    EXPECT_EQ(sync.gaps(), 1u);
    EXPECT_FALSE(sync.book().best(Side::Buy)); // 不可信的盘口不留着
    EXPECT_EQ(sync.on_update(Update{126, 130, 125, {{990, 8}}, {}}), S::NeedSnapshot);
    // 快照比存着的第一条还旧（115 < 121）：接不上，要更新的
    EXPECT_EQ(sync.on_snapshot({115, bids, asks}), S::NeedSnapshot);
    // 刚好等于 u 也算接得上
    EXPECT_EQ(sync.on_snapshot({125, bids, asks}), S::Synced);
    sync.book().top(Side::Buy, 9, out);
    EXPECT_EQ(out, (std::vector<Level>{{1000, 1}, {990, 8}}));
    EXPECT_EQ(sync.gaps(), 1u);
}

TYPED_TEST(BookTest, SnapshotNewerThanEverythingWaitsForTheNextUpdate) {
    using Sync = BookSync<TypeParam>;
    using S = typename Sync::State;
    Sync sync(make_book<TypeParam>());
    sync.on_update(Update{1, 5, 0, {}, {}});
    const std::vector<Level> bids{{1000, 5}};
    EXPECT_EQ(sync.on_snapshot({50, bids, {}}), S::AwaitingUpdate);
    EXPECT_EQ(sync.on_update(Update{40, 49, 39, {{1000, 1}}, {}}), S::AwaitingUpdate); // 旧的
    // 只有第一条看 U 和 u，不看 pu
    EXPECT_EQ(sync.on_update(Update{50, 60, 49, {{1000, 2}}, {}}), S::Synced);
    EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, 2}));
    sync.reset();
    EXPECT_EQ(sync.state(), S::NeedSnapshot);
    EXPECT_EQ(sync.gaps(), 0u);
    EXPECT_EQ(sync.on_snapshot({50, bids, {}}), S::AwaitingUpdate);
    // 等第一条时发现已经断了
    EXPECT_EQ(sync.on_update(Update{51, 60, 50, {}, {}}), S::NeedSnapshot);
}

// 重复请求了快照，后一份晚到：不能把好的盘口扔掉。
TYPED_TEST(BookTest, SnapshotsThatAreNotNeededAreIgnored) {
    using Sync = BookSync<TypeParam>;
    using S = typename Sync::State;
    Sync sync(make_book<TypeParam>());
    const std::vector<Level> good{{1000, 5}}, other{{1000, 77}};
    EXPECT_EQ(sync.on_snapshot({100, good, {}}), S::AwaitingUpdate);
    // 95-99 已经包含在 100 里，丢掉了；再退回 98 的话，下一条就接不上了
    EXPECT_EQ(sync.on_update(Update{95, 99, 94, {}, {}}), S::AwaitingUpdate);
    EXPECT_EQ(sync.on_snapshot({98, other, {}}), S::AwaitingUpdate);
    EXPECT_EQ(sync.on_update(Update{100, 110, 99, {{990, 6}}, {}}), S::Synced);
    for (std::int64_t id : {105, 110, 115}) { // 比盘口旧、一样新、更新
        EXPECT_EQ(sync.on_snapshot({id, other, {}}), S::Synced);
        EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, 5}));
    }
    EXPECT_EQ(sync.on_update(Update{111, 120, 110, {{1000, 7}}, {}}), S::Synced);
    EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, 7}));
    EXPECT_EQ(sync.gaps(), 0u);
    // 等第一条增量时来了更新的，换成新的
    sync.reset();
    EXPECT_EQ(sync.on_snapshot({200, good, {}}), S::AwaitingUpdate);
    EXPECT_EQ(sync.on_snapshot({210, other, {}}), S::AwaitingUpdate);
    EXPECT_EQ(sync.on_update(Update{206, 215, 205, {}, {}}), S::Synced);
    EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, 77}));
}

TYPED_TEST(BookTest, SyncRejectsNonsense) {
    BookSync<TypeParam> sync(make_book<TypeParam>());
    const std::vector<Level> negative{{1000, -1}}, zero{{0, 1}};
    EXPECT_THROW(sync.on_snapshot({1, negative, {}}), std::invalid_argument);
    EXPECT_THROW(sync.on_snapshot({1, {}, zero}), std::invalid_argument);
}

TYPED_TEST(BookTest, OldestUpdatesAreDroppedWhenNoSnapshotComes) {
    using Sync = BookSync<TypeParam>;
    using S = typename Sync::State;
    Sync sync(make_book<TypeParam>());
    const auto n = static_cast<std::int64_t>(Sync::kMaxPending) + 100;
    for (std::int64_t i = 1; i <= n; ++i)
        sync.on_update(Update{i, i, i - 1, {{1000, i}}, {}});
    EXPECT_EQ(sync.on_snapshot({50, {}, {}}), S::NeedSnapshot); // 第 50 条已经丢了，不能假装接上
    EXPECT_EQ(sync.on_snapshot({200, {}, {}}), S::Synced);
    EXPECT_EQ(sync.book().best(Side::Buy), (Level{1000, n}));
}

// 模拟交易所：自己维护一份真盘口，产出增量；中间随机丢消息、随机时刻给快照（快照有延迟）。
// 三种结构只要显示已同步，内容就必须和真盘口逐档相同。
TEST(BookSync, AllBooksMatchTheExchangeUnderLoss) {
    struct Truth {
        std::map<std::int64_t, std::int64_t, std::greater<>> bids;
        std::map<std::int64_t, std::int64_t> asks;
        std::int64_t last_id = 1000;
    } truth;
    const auto levels = [](const auto& side) {
        std::vector<Level> out;
        for (const auto& [p, q] : side)
            out.push_back({p, q});
        return out;
    };
    std::mt19937 rng(11);
    std::int64_t mid = 100'000;
    BookSync<MapBook> a;
    BookSync<VectorBook> b;
    BookSync<LadderBook> c(LadderBook{kTick});
    struct Snapshot {
        std::int64_t id = 0;
        std::vector<Level> bids, asks;
        int deliver_in = -1;
    } snapshot;
    int synced_checks = 0, losses = 0;
    bool lost_last = false; // 刚丢了一条，下一条来之前盘口还不知道自己落后了
    for (int step = 0; step < 30'000; ++step) {
        mid += (static_cast<std::int64_t>(rng() % 5) - 2) * kTick;
        Update u{truth.last_id + 1,
                 truth.last_id + 1 + static_cast<std::int64_t>(rng() % 5),
                 truth.last_id,
                 {},
                 {}};
        truth.last_id = u.u;
        for (int i = 0; i < 8; ++i) {
            const auto away = static_cast<std::int64_t>(rng() % 60) + 1;
            const std::int64_t qty = rng() % 3 == 0 ? 0 : static_cast<std::int64_t>(rng() % 1000);
            const bool bid = rng() % 2 == 0;
            const std::int64_t price = mid + (bid ? -away : away) * kTick;
            // 同一条增量里一档只出现一次
            auto& changes = bid ? u.bids : u.asks;
            if (std::ranges::any_of(changes, [&](const Level& l) { return l.price == price; }))
                continue;
            changes.push_back({price, qty});
            const auto apply = [&](auto& side) {
                if (qty == 0)
                    side.erase(price);
                else
                    side[price] = qty;
            };
            bid ? apply(truth.bids) : apply(truth.asks);
        }
        lost_last = rng() % 200 == 0;
        if (lost_last) {
            ++losses;
        } else {
            a.on_update(u);
            b.on_update(u);
            c.on_update(u);
        }
        ASSERT_EQ(static_cast<int>(a.state()), static_cast<int>(b.state()));
        ASSERT_EQ(static_cast<int>(a.state()), static_cast<int>(c.state()));
        if (a.state() == SyncStates::NeedSnapshot && snapshot.deliver_in < 0)
            snapshot = {truth.last_id, levels(truth.bids), levels(truth.asks),
                        static_cast<int>(rng() % 10)};
        if (snapshot.deliver_in >= 0 && snapshot.deliver_in-- == 0) {
            const DepthSnapshot s{snapshot.id, snapshot.bids, snapshot.asks};
            a.on_snapshot(s);
            b.on_snapshot(s);
            c.on_snapshot(s);
        }
        if (a.state() != SyncStates::Synced || lost_last)
            continue;
        std::vector<Level> x, y, z;
        for (Side side : {Side::Buy, Side::Sell}) {
            a.book().top(side, 1000, x);
            b.book().top(side, 1000, y);
            c.book().top(side, 1000, z);
            ASSERT_EQ(x, y);
            ASSERT_EQ(x, z);
            ASSERT_EQ(a.book().best(side), b.book().best(side));
            ASSERT_EQ(a.book().best(side), c.book().best(side));
            ASSERT_EQ(x.size(), c.book().size(side));
            ASSERT_EQ(x.size(), b.book().size(side));
            ASSERT_EQ(x, side == Side::Buy ? levels(truth.bids) : levels(truth.asks));
        }
        ++synced_checks;
    }
    EXPECT_GT(losses, 50);
    EXPECT_GT(a.gaps(), 50u);
    EXPECT_GT(synced_checks, 10'000);
}

} // namespace

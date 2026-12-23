// X3：三种盘口结构的更新和查询。记录见 docs/perf/x3-book.md。
//
// 两种数据：
//   随机造的：价格随机游走，九成的变化落在离中间价 20 档以内，其余散到 1000 档
//   RealUpdate：录下来的币安增量深度，先全部解析好，只量改盘口（含编号核对）
//               RealChangeDistance 说明这些变化离最优价多远
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <type_traits>
#include <vector>

#include "common.hpp"
#include "depth_books.hpp"
#include "quant/md/book.hpp"

using namespace quant::md;
using quant::core::Side;

namespace {

constexpr std::int64_t kTick = 10;

struct Change {
    Side side;
    std::int64_t price, qty;
};

// 开头铺满 depth 档，后面是变化。
std::vector<Change> make_changes(int depth, std::size_t count) {
    std::mt19937 rng(5);
    std::vector<Change> out;
    std::int64_t mid = 1'000'000;
    for (int i = 1; i <= depth; ++i) {
        out.push_back({Side::Buy, mid - i * kTick, 1 + i});
        out.push_back({Side::Sell, mid + i * kTick, 1 + i});
    }
    while (out.size() < count) {
        if (rng() % 20 == 0)
            mid += (static_cast<std::int64_t>(rng() % 3) - 1) * kTick;
        const auto away = static_cast<std::int64_t>(rng() % 10 != 0 ? rng() % 20 : rng() % 1000);
        const bool bid = rng() % 2 == 0;
        const std::int64_t qty = rng() % 3 == 0 ? 0 : static_cast<std::int64_t>(rng() % 10'000 + 1);
        out.push_back(
            {bid ? Side::Buy : Side::Sell, mid + (bid ? -1 - away : 1 + away) * kTick, qty});
    }
    return out;
}

template <class Book> Book make_book() {
    if constexpr (std::is_same_v<Book, LadderBook>)
        return LadderBook(kTick);
    else
        return Book{};
}

template <class Book> void Update(benchmark::State& state) {
    const auto depth = static_cast<int>(state.range(0));
    const auto changes = make_changes(depth, 500'000);
    const auto warm = static_cast<std::size_t>(depth) * 2;
    for (auto _ : state) {
        state.PauseTiming();
        auto book = make_book<Book>();
        for (std::size_t i = 0; i < warm; ++i)
            book.set(changes[i].side, changes[i].price, changes[i].qty);
        state.ResumeTiming();
        for (std::size_t i = warm; i < changes.size(); ++i)
            book.set(changes[i].side, changes[i].price, changes[i].qty);
        benchmark::DoNotOptimize(book.best(Side::Buy));
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(changes.size() - warm));
}

template <class Book> Book filled(int depth) {
    auto book = make_book<Book>();
    for (const auto& c : make_changes(depth, 100'000))
        book.set(c.side, c.price, c.qty);
    return book;
}

template <class Book> void Best(benchmark::State& state) {
    const auto book = filled<Book>(static_cast<int>(state.range(0)));
    for (auto _ : state)
        benchmark::DoNotOptimize(book.best(Side::Buy));
}

template <class Book> void Top20(benchmark::State& state) {
    const auto book = filled<Book>(static_cast<int>(state.range(0)));
    std::vector<Level> out;
    for (auto _ : state) {
        book.top(Side::Buy, 20, out);
        benchmark::DoNotOptimize(out.data());
        benchmark::ClobberMemory();
    }
}

// 真实的增量，先解析好放在内存里。开头一段（到每个品种都同步上为止）不算时间，
// 装快照的开销另外有 Snapshot 量，数组第一次扩大的开销也在那一段里。
struct Replayed {
    std::vector<quant::core::Instrument> instruments;
    std::vector<quant::mdbench::DepthFrame> frames;
    std::size_t warm = 0;    // 前面这么多条不算
    std::int64_t levels = 0; // 后面这些一共多少档变化
};
template <class Books> void apply(Books& books, const quant::mdbench::DepthFrame& f) {
    if (f.kind == quant::mdbench::DepthFrame::Kind::Snapshot)
        books.on_snapshot(f);
    else
        books.on_update(f);
}
const Replayed& replayed() {
    static const Replayed r = [] {
        const auto rec = quant::mdbench::load({bench_file("depth.rec")});
        Replayed out{quant::mdbench::parse_symbols_frame(rec.frames.at(0).bytes), {}};
        quant::mdbench::DepthParser parser(out.instruments);
        for (std::size_t i = 1; i < rec.frames.size(); ++i) {
            if (rec.frames[i].bytes.starts_with("{\"symbols\""))
                continue;
            parser.parse(rec.frames[i].bytes, out.frames.emplace_back());
        }
        quant::mdbench::DepthBooks<MapBook> books(out.instruments,
                                                  [](const auto&) { return MapBook{}; });
        while (out.warm < out.frames.size() && books.usable_count() < books.size())
            apply(books, out.frames[out.warm++]);
        for (std::size_t i = out.warm; i < out.frames.size(); ++i)
            out.levels +=
                static_cast<std::int64_t>(out.frames[i].bids.size() + out.frames[i].asks.size());
        return out;
    }();
    return r;
}
template <class Book> quant::mdbench::DepthBooks<Book> empty_books() {
    return {replayed().instruments, [](const auto&) {
                if constexpr (std::is_same_v<Book, LadderBook>)
                    return LadderBook(1); // 不能用品种的最小价格变动，见 depth_books.cpp
                else
                    return Book{};
            }};
}
template <class Book> void RealUpdate(benchmark::State& state) {
    const Replayed& r = replayed();
    if (r.levels == 0)
        return state.SkipWithError("录制太短，没有一刻是全部品种都同步着的");
    for (auto _ : state) {
        state.PauseTiming();
        auto books = empty_books<Book>();
        for (std::size_t i = 0; i < r.warm; ++i)
            apply(books, r.frames[i]);
        state.ResumeTiming();
        for (std::size_t i = r.warm; i < r.frames.size(); ++i)
            apply(books, r.frames[i]);
        if (books.usable_count() != books.size())
            state.SkipWithError("最后有品种没同步上：" + books.reject_reason());
    }
    state.SetItemsProcessed(state.iterations() * r.levels);
}

// 不量快慢，只数上面那些变化落在哪：离最优价多远，有序数组要为它挪多少档。
struct Counts {
    std::array<std::int64_t, 4> away{};  // 前面还有不到 20、100、1000 档，1000 档以上
    std::int64_t resized = 0, moved = 0; // 新增或删除了几档，为此一共挪了几档
} counts;
struct CountingBook {
    std::array<std::vector<std::int64_t>, 2> sides; // 和 VectorBook 一样排，最优在末尾

    void set(Side side, std::int64_t price, std::int64_t qty) {
        auto& keys = sides[static_cast<std::size_t>(side)];
        const std::int64_t key = book_key(side, price);
        const auto at = std::ranges::lower_bound(keys, key, std::greater<>{});
        const bool has = at != keys.end() && *at == key;
        const std::int64_t ahead = keys.end() - at - has;
        ++counts.away[ahead < 20 ? 0 : ahead < 100 ? 1 : ahead < 1000 ? 2 : 3];
        if (has == (qty != 0)) // 只改数量，或者删的本来就没有
            return;
        ++counts.resized;
        counts.moved += ahead;
        if (has)
            keys.erase(at);
        else
            keys.insert(at, key);
    }
    void clear() { sides = {}; }
};
void RealChangeDistance(benchmark::State& state) {
    const Replayed& r = replayed();
    for (auto _ : state) {
        auto books = empty_books<CountingBook>();
        for (std::size_t i = 0; i < r.frames.size(); ++i) {
            if (i == r.warm)
                counts = {};
            apply(books, r.frames[i]);
        }
    }
    const auto percent = [&](std::int64_t n) {
        return 100.0 * static_cast<double>(n) / static_cast<double>(r.levels);
    };
    state.counters["changes"] = static_cast<double>(r.levels);
    state.counters["under_20_pct"] = percent(counts.away[0]);
    state.counters["under_100_pct"] = percent(counts.away[1]);
    state.counters["under_1000_pct"] = percent(counts.away[2]);
    state.counters["over_1000_pct"] = percent(counts.away[3]);
    state.counters["resized_pct"] = percent(counts.resized);
    state.counters["moved_per_resize"] =
        static_cast<double>(counts.moved) /
        static_cast<double>(std::max<std::int64_t>(counts.resized, 1));
}
BENCHMARK(RealChangeDistance)->Iterations(1)->Unit(benchmark::kMillisecond);

// 录制结束时的真实盘口，每个品种取一次前 20 档。
template <class Book> void RealTop20(benchmark::State& state) {
    auto books = empty_books<Book>();
    for (const auto& f : replayed().frames)
        apply(books, f);
    std::vector<Level> out;
    for (auto _ : state)
        for (std::size_t i = 0; i < books.size(); ++i) {
            books.book(i).top(Side::Buy, 20, out);
            benchmark::DoNotOptimize(out.data());
            benchmark::ClobberMemory();
        }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(books.size()));
}
BENCHMARK(RealTop20<MapBook>);
BENCHMARK(RealTop20<VectorBook>);
BENCHMARK(RealTop20<LadderBook>);

// 装一份快照：每边 1000 档。币安给的是从最优往外排，参数 1 是反过来、从最远往里装。
template <class Book> void Snapshot(benchmark::State& state) {
    std::vector<Change> levels = make_changes(1000, 0);
    if (state.range(0) == 1)
        std::reverse(levels.begin(), levels.end());
    auto book = make_book<Book>();
    for (auto _ : state) {
        book.clear();
        for (const Change& c : levels)
            book.set(c.side, c.price, c.qty);
        benchmark::DoNotOptimize(book.best(Side::Buy));
    }
}
BENCHMARK(Snapshot<MapBook>)->Arg(0)->Arg(1)->Unit(benchmark::kMicrosecond);
BENCHMARK(Snapshot<VectorBook>)->Arg(0)->Arg(1)->Unit(benchmark::kMicrosecond);
BENCHMARK(Snapshot<LadderBook>)->Arg(0)->Arg(1)->Unit(benchmark::kMicrosecond);

BENCHMARK(RealUpdate<MapBook>)->Unit(benchmark::kMillisecond);
BENCHMARK(RealUpdate<VectorBook>)->Unit(benchmark::kMillisecond);
BENCHMARK(RealUpdate<LadderBook>)->Unit(benchmark::kMillisecond);
BENCHMARK(Update<MapBook>)->Arg(100)->Arg(1000)->Unit(benchmark::kMillisecond);
BENCHMARK(Update<VectorBook>)->Arg(100)->Arg(1000)->Unit(benchmark::kMillisecond);
BENCHMARK(Update<LadderBook>)->Arg(100)->Arg(1000)->Unit(benchmark::kMillisecond);
BENCHMARK(Best<MapBook>)->Arg(1000);
BENCHMARK(Best<VectorBook>)->Arg(1000);
BENCHMARK(Best<LadderBook>)->Arg(1000);
BENCHMARK(Top20<MapBook>)->Arg(1000);
BENCHMARK(Top20<VectorBook>)->Arg(1000);
BENCHMARK(Top20<LadderBook>)->Arg(1000);

} // namespace

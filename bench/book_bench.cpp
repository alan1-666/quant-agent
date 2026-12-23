// X3：三种盘口结构的更新和查询。记录见 docs/perf/x3-book.md。
// 数据是随机造的，不是真实行情：价格随机游走，九成的变化落在离中间价 20 档以内，其余散到 1000
// 档以外。
#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <type_traits>
#include <vector>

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

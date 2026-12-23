// X4：simdjson On-Demand（现在用的）对比 nlohmann/json。同一批录下来的真实帧，做同样的事：
// 解析出每个字段、换成定点数、核对。两边结果逐字节相同由 mdbench_test 保证。
// 记录见 docs/perf/x4-json.md。
//
// Hyperliquid 那边线上用的是 simdjson 的 DOM 接口，不是 On-Demand。
#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#include <nlohmann/json.hpp>

#include "common.hpp"
#include "depth_books.hpp"
#include "json_parsers.hpp"
#include "quant/core/refdata.hpp"
#include "replay.hpp"

// 数一数分配了几次内存。只有一个线程，普通变量就行。
static std::int64_t g_allocations = 0;
void* operator new(std::size_t n) {
    ++g_allocations;
    if (void* p = std::malloc(n))
        return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

using namespace quant;
using namespace quant::mdbench;

namespace {

std::vector<core::Instrument> instruments(core::Venue venue) {
    std::vector<core::Instrument> out;
    for (const auto& i : core::load_refdata(bench_file("refdata.json").string()))
        if (i.venue == core::to_string(venue))
            out.push_back(i);
    return out;
}

// 每一轮把整个文件过一遍。parse(第几帧, 帧)。
template <class F> void run(benchmark::State& state, const Recording& rec, F parse) {
    const std::int64_t before = g_allocations;
    for (auto _ : state)
        for (const Frame& f : rec.frames)
            parse(f);
    const auto frames = state.iterations() * static_cast<std::int64_t>(rec.frames.size());
    state.counters["allocs_per_frame"] =
        static_cast<double>(g_allocations - before) / static_cast<double>(frames);
    state.SetItemsProcessed(frames);
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(rec.bytes));
}

void Binance_simdjson(benchmark::State& state) {
    const Recording rec = load({bench_file("binance_um.rec")});
    venues::binance::FrameParser p(instruments(core::Venue::BinanceUm));
    core::Msg msg;
    run(state, rec, [&](const Frame& f) {
        benchmark::DoNotOptimize(p.parse(f.bytes, f.recv_ts, msg));
        benchmark::DoNotOptimize(msg);
    });
}
void Binance_nlohmann(benchmark::State& state) {
    const Recording rec = load({bench_file("binance_um.rec")});
    const NlohmannBinance p(instruments(core::Venue::BinanceUm));
    core::Msg msg;
    run(state, rec, [&](const Frame& f) {
        benchmark::DoNotOptimize(p.parse(f.bytes, f.recv_ts, msg));
        benchmark::DoNotOptimize(msg);
    });
}
void Hyperliquid_simdjson_dom(benchmark::State& state) {
    const Recording rec = load({bench_file("hyperliquid.rec")});
    venues::hyperliquid::MarketParser p(instruments(core::Venue::Hyperliquid));
    run(state, rec, [&](const Frame& f) { benchmark::DoNotOptimize(p.parse(f.recv_ts, f.bytes)); });
}
void Hyperliquid_nlohmann(benchmark::State& state) {
    const Recording rec = load({bench_file("hyperliquid.rec")});
    const NlohmannHyperliquid p(instruments(core::Venue::Hyperliquid));
    run(state, rec, [&](const Frame& f) { benchmark::DoNotOptimize(p.parse(f.recv_ts, f.bytes)); });
}
void Depth(benchmark::State& state, Json library) {
    const Recording rec = load({bench_file("depth.rec")});
    DepthParser p(parse_symbols_frame(rec.frames.at(0).bytes), library);
    DepthFrame out;
    run(state, rec, [&](const Frame& f) {
        if (f.bytes.starts_with("{\"symbols\""))
            return;
        p.parse(f.bytes, out);
        benchmark::DoNotOptimize(out);
    });
}
// 只把文本变成 nlohmann 的树，一个字段都不取。上面 nlohmann 那几行里有多少时间花在这一步。
void NlohmannTreeOnly(benchmark::State& state, const char* file) {
    const Recording rec = load({bench_file(file)});
    run(state, rec,
        [&](const Frame& f) { benchmark::DoNotOptimize(nlohmann::json::parse(f.bytes)); });
}

BENCHMARK(Binance_simdjson);
BENCHMARK(Binance_nlohmann);
BENCHMARK_CAPTURE(NlohmannTreeOnly, binance, "binance_um.rec");
BENCHMARK(Hyperliquid_simdjson_dom);
BENCHMARK(Hyperliquid_nlohmann);
BENCHMARK_CAPTURE(NlohmannTreeOnly, hyperliquid, "hyperliquid.rec");
BENCHMARK_CAPTURE(Depth, simdjson, Json::Simdjson);
BENCHMARK_CAPTURE(Depth, nlohmann, Json::Nlohmann);
BENCHMARK_CAPTURE(NlohmannTreeOnly, depth, "depth.rec");

} // namespace

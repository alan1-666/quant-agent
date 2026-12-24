#include "quant/wasm/strategy_module.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

#include <gtest/gtest.h>
#include <wasmtime.hh>

using namespace quant::wasm;

namespace {

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.good()) << path;
    return {std::istreambuf_iterator<char>(in), {}};
}

std::vector<std::uint8_t> seed() {
    return read_file(QUANT_SEED_WASM);
}

// 把文本格式的模块转成二进制。测试里的坏模块都用文本手写。
std::vector<std::uint8_t> wat(const std::string& text) {
    return wasmtime::wat2wasm(text).unwrap();
}

std::string le32(std::initializer_list<std::uint32_t> words) {
    std::string out;
    for (auto w : words)
        for (int i = 0; i < 4; ++i) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\%02x", (w >> (8 * i)) & 0xff);
            out += hex;
        }
    return out;
}

// 一个最小的「合格」模块，各处可以替换成坏的：
//   地址 0   策略声明：版本 2，1 分钟线，回看 1 根，一个品种，成员固定，编号 7
//   地址 64  panic 缓冲区（长度 0）
//   地址 128 输入缓冲区
//   地址 512 输出：一个目标，品种 7，仓位 0.5
struct Toy {
    std::string imports;
    std::string memory = "(memory (export \"memory\") 1)";
    std::string spec = le32({2, 1, 1, 1, 0, 7});
    std::string output = le32({1, 0, 7, 0}) + "\\00\\00\\00\\00\\00\\00\\e0\\3f"; // 0.5
    std::string spec_fn = "(func (export \"qs_spec\") (result i32) i32.const 0)";
    std::string input_fn = "(func (export \"qs_input\") (param i32) (result i32) i32.const 128)";
    std::string on_bar_body = "i32.const 512";
    std::string panic_body = "i32.const 64";

    std::vector<std::uint8_t> build() const {
        return wat("(module " + imports + memory + "(data (i32.const 0) \"" + spec + "\")" +
                   "(data (i32.const 512) \"" + output + "\")" + spec_fn + input_fn +
                   "(func (export \"qs_on_bar\") (param i32) (result i32) " + on_bar_body + ")" +
                   "(func (export \"qs_panic_buf\") (result i32) " + panic_body + "))");
    }
};

layout::BarInput bar(std::uint32_t id, std::int64_t open_time_ns, double close) {
    return {id, 0, open_time_ns, close, close, close, close, 1.0, 0.0, 0.0};
}

std::string load_error(const std::vector<std::uint8_t>& bytes, Limits limits = {}) {
    try {
        StrategyModule m(bytes, limits);
    } catch (const LoadError& e) {
        return e.what();
    }
    return "";
}

std::string run_error(const Toy& toy, Limits limits = {}) {
    StrategyModule m(toy.build(), limits);
    auto b = bar(7, 0, 1.0);
    try {
        m.on_bar(60'000'000'000, {&b, 1});
    } catch (const StrategyError& e) {
        // 出过错之后不能再用
        EXPECT_THROW(m.on_bar(0, {}), StrategyError);
        return e.what();
    }
    return "";
}

#define EXPECT_CONTAINS(text, part)                                                                \
    EXPECT_NE(std::string(text).find(part), std::string::npos) << text

constexpr std::int64_t kMinute = 60'000'000'000, kHour = 60 * kMinute;

} // namespace

// ---- 真实的种子策略 ----

TEST(Seed, SpecIsReadFromTheModule) {
    StrategyModule m(seed());
    EXPECT_EQ(m.spec().bar_minutes, 60u);
    EXPECT_EQ(m.spec().warmup_bars, 168u);
    EXPECT_EQ(m.spec().instruments, std::vector<std::uint32_t>{1});
    EXPECT_FALSE(m.spec().rolling);
    Toy toy;
    toy.spec = le32({2, 1, 1, 1, 1, 7});
    EXPECT_TRUE(StrategyModule(toy.build()).spec().rolling);
}

// 和 strategies/seed 里的本机测试用同一组输入，结果必须一位不差。
TEST(Seed, MatchesTheNativeResultBitForBit) {
    StrategyModule m(seed());
    double price = 100.0;
    std::vector<Target> last;
    for (int i = 0; i < 200; ++i) {
        price *= 1.0 + 0.0005 + (i % 2 == 0 ? 0.02 : -0.02);
        auto open_time = (i + 1) * kHour - kMinute;
        auto b = bar(1, open_time, price);
        auto out = m.on_bar(open_time + kMinute, {&b, 1});
        if (i < 167)
            EXPECT_TRUE(out.empty()) << i; // 没攒够一周
        if (!out.empty())
            last.assign(out.begin(), out.end());
    }
    ASSERT_EQ(last.size(), 1u);
    EXPECT_EQ(last[0], (Target{1, 0.2035903592612257}));
    EXPECT_GT(m.last_fuel_used(), 0u);
    EXPECT_LT(m.last_fuel_used(), 1'000'000u); // 一次调用远用不到上限
}

TEST(Seed, LastInputIsTheExactBytesGivenToTheModule) {
    StrategyModule m(seed());
    auto b = bar(1, 59 * kMinute, 123.5);
    m.on_bar(kHour, {&b, 1}, true);
    auto in = m.last_input();
    ASSERT_EQ(in.size(), 16u + 72u);
    layout::InputHeader h;
    std::memcpy(&h, in.data(), sizeof h);
    EXPECT_EQ(h.now_ns, kHour);
    EXPECT_EQ(h.n_bars, 1u);
    EXPECT_EQ(h.flags, layout::kFlagWarmup);
    EXPECT_EQ(std::memcmp(in.data() + 16, &b, sizeof b), 0);
}

TEST(Seed, PanicMessageFromTheStrategyReachesTheHost) {
    StrategyModule m(seed());
    auto b = bar(99, 0, 1.0); // 策略没声明这个品种，sdk 会 panic
    try {
        m.on_bar(kMinute, {&b, 1});
        FAIL();
    } catch (const StrategyError& e) {
        EXPECT_CONTAINS(e.what(), "品种 99 不在");
    }
    EXPECT_THROW(m.on_bar(0, {}), StrategyError);
}

// 量沙箱里每次调用的耗时，和本机直接跑的对比（docs/perf）。平时不跑：
// build/release/libs/wasm/wasm_test --gtest_also_run_disabled_tests --gtest_filter='*Bench*'
TEST(Seed, DISABLED_BenchCallsPerSecond) {
    constexpr int kCalls = 1'533'600; // 和三年回测一样多
    StrategyModule m(seed());
    std::vector<layout::BarInput> bars;
    double price = 50'000.0;
    for (int i = 0; i < kCalls; ++i) {
        price *= 1.0 + (i % 2 == 0 ? 0.0003 : -0.00029);
        bars.push_back(bar(1, i * kMinute, price));
    }
    std::uint64_t fuel = 0, max_fuel = 0;
    std::size_t targets = 0;
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kCalls; ++i) {
        targets += m.on_bar(bars[i].open_time_ns + kMinute, {&bars[i], 1}).size();
        fuel += m.last_fuel_used();
        max_fuel = std::max(max_fuel, m.last_fuel_used());
    }
    double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("沙箱：%d 次调用 %.3f 秒，每次 %.0f 纳秒；平均每次 %.0f 条指令，最多 %llu "
                "条；给出目标 %zu 次\n",
                kCalls, seconds, seconds / kCalls * 1e9, static_cast<double>(fuel) / kCalls,
                static_cast<unsigned long long>(max_fuel), targets);
}

TEST(Seed, TooLittleFuelStopsTheCall) {
    EXPECT_CONTAINS(load_error(seed(), {.fuel_per_call = 10}), "fuel");
}

// ---- 手写的模块：先确认合格的能过，再逐个弄坏 ----

TEST(Toy, WellFormedModuleLoadsAndRuns) {
    StrategyModule m(Toy{}.build());
    EXPECT_EQ(m.spec().instruments, std::vector<std::uint32_t>{7});
    auto b = bar(7, 0, 1.0);
    auto out = m.on_bar(kMinute, {&b, 1});
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], (Target{7, 0.5}));
}

TEST(Toy, InputBufferIsRequestedOnceAndAgainOnlyWhenItMustGrow) {
    // 每次 qs_input 都给一块新地址（1024、2048），第三次直接 trap。
    // qs_on_bar 把当前缓冲区里第一根线的开盘价原样当成目标仓位返回。
    Toy toy;
    toy.input_fn = "(global $at (mut i32) (i32.const 0))"
                   "(func (export \"qs_input\") (param i32) (result i32)"
                   " (global.set $at (i32.add (global.get $at) (i32.const 1024)))"
                   " (if (i32.gt_u (global.get $at) (i32.const 2048)) (then unreachable))"
                   " global.get $at)";
    toy.on_bar_body = "(f64.store (i32.const 528) (f64.load offset=32 (global.get $at)))"
                      " i32.const 512";
    StrategyModule m(toy.build());
    auto weight = [&](std::initializer_list<double> prices) {
        std::vector<layout::BarInput> bars;
        for (double p : prices)
            bars.push_back(bar(7, 0, p));
        return m.on_bar(kMinute, bars)[0].weight;
    };
    EXPECT_EQ(weight({0.1}), 0.1);      // 第一次要地址
    EXPECT_EQ(weight({0.2}), 0.2);      // 接着用
    EXPECT_EQ(weight({0.3, 0.9}), 0.3); // 装不下了，再要一次
    EXPECT_EQ(weight({0.4}), 0.4);      // 变小不用再要
    EXPECT_EQ(weight({0.5, 0.9}), 0.5);
}

TEST(Load, RejectsGarbage) {
    EXPECT_CONTAINS(load_error({1, 2, 3}), "不是合法的 wasm");
}

TEST(Load, CompilingAloneNeitherLinksNorRuns) {
    Toy toy;
    toy.imports = "(import \"env\" \"now\" (func (result i64)))";
    EXPECT_NO_THROW(check_compiles(toy.build()));
    EXPECT_THROW(check_compiles({}), LoadError);
}

TEST(Load, RejectsAnyImport) {
    Toy toy;
    toy.imports = "(import \"env\" \"now\" (func (result i64)))";
    EXPECT_CONTAINS(load_error(toy.build()), "导入了 env.now");
}

TEST(Load, RejectsMissingOrMistypedExports) {
    Toy no_spec;
    no_spec.spec_fn = "";
    EXPECT_CONTAINS(load_error(no_spec.build()), "缺少导出函数 qs_spec");

    Toy wrong_type;
    wrong_type.input_fn = "(func (export \"qs_input\") (param i64) (result i32) i32.const 128)";
    EXPECT_CONTAINS(load_error(wrong_type.build()), "qs_input 的签名不对");

    Toy no_memory;
    no_memory.memory = "(memory 1)";
    EXPECT_CONTAINS(load_error(no_memory.build()), "没有导出内存");
}

TEST(Load, RejectsAbiVersionMismatch) {
    Toy toy;
    toy.spec = le32({1, 1, 1, 1, 0, 7});
    EXPECT_CONTAINS(load_error(toy.build()), "约定版本不一致：模块是 1");
}

TEST(Load, RejectsUnreasonableSpec) {
    Toy zero_period;
    zero_period.spec = le32({2, 0, 1, 1, 0, 7});
    EXPECT_CONTAINS(load_error(zero_period.build()), "必须大于 0");

    Toy huge;
    huge.spec = le32({2, 1, 1, 0xffffffff, 0, 7});
    EXPECT_CONTAINS(load_error(huge.build()), "品种数不合理");

    Toy duplicate;
    duplicate.spec = le32({2, 1, 1, 2, 0, 7, 7});
    EXPECT_CONTAINS(load_error(duplicate.build()), "重复的品种");
}

TEST(Load, RejectsSpecAddressOutsideMemory) {
    Toy toy;
    toy.spec_fn =
        "(func (export \"qs_spec\") (result i32) i32.const 65530)"; // 离内存末尾只剩 6 字节
    EXPECT_CONTAINS(load_error(toy.build()), "策略声明 的地址越界");
}

TEST(Load, RejectsMemoryOverTheLimit) {
    Toy toy;
    toy.memory = "(memory (export \"memory\") 4)"; // 4 页 = 256 KiB
    EXPECT_NE(load_error(toy.build(), {.memory_bytes = 128 * 1024}), "");
    EXPECT_EQ(load_error(toy.build(), {.memory_bytes = 256 * 1024}), "");
}

TEST(Run, InfiniteLoopRunsOutOfFuel) {
    Toy toy;
    toy.on_bar_body = "(loop br 0) i32.const 512";
    EXPECT_CONTAINS(run_error(toy, {.fuel_per_call = 100'000}), "fuel");
}

// ---- 限时。下面把指令数额度放到用不完，能停下来只能是因为到了时间 ----

constexpr Limits kTimed{.fuel_per_call = std::uint64_t{1} << 60, .wall_ms = 100};
const std::string kForever = "(loop (br 0))";

TEST(Time, AnEndlessCallIsCutOff) {
    Toy on_bar;
    on_bar.on_bar_body = kForever + " i32.const 512";
    EXPECT_CONTAINS(run_error(on_bar, kTimed), "qs_on_bar 出错：跑得太久，一次最多 100 毫秒");

    Toy input;
    input.input_fn =
        "(func (export \"qs_input\") (param i32) (result i32) " + kForever + " i32.const 128)";
    EXPECT_CONTAINS(run_error(input, kTimed), "qs_input 出错：跑得太久");
}

// 装载时模块有三处能跑自己的代码：start、qs_panic_buf、qs_spec。
TEST(Time, AnEndlessLoadIsCutOff) {
    Toy start;
    start.imports = "(func $spin " + kForever + ") (start $spin)";
    EXPECT_CONTAINS(load_error(start.build(), kTimed), "实例化失败：跑得太久");

    Toy spec;
    spec.spec_fn = "(func (export \"qs_spec\") (result i32) " + kForever + " i32.const 0)";
    EXPECT_CONTAINS(load_error(spec.build(), kTimed), "qs_spec 出错：跑得太久");

    Toy panic;
    panic.panic_body = kForever + " i32.const 64";
    EXPECT_CONTAINS(load_error(panic.build(), kTimed), "qs_panic_buf 出错：跑得太久");
}

// 三处合起来算一次。各给一份的话，每处都卡着上限跑，装载就能占三倍的时间。
TEST(Time, TheStepsOfLoadingShareOneAllowance) {
    auto spin = [](std::uint64_t times) {
        return "(local $n i64) (local.set $n (i64.const " + std::to_string(times) +
               ")) (loop $l (br_if $l (i64.ne (i64.const 0) "
               "(local.tee $n (i64.sub (local.get $n) (i64.const 1))))))";
    };
    // 先量这台机器转多快，取最快的一次：偶尔慢下来只会让后面更容易超时。量的时候也要限时，
    // 限时编出来的代码每转一圈多看一眼钟，慢一些
    constexpr std::uint64_t kTurns = 20'000'000;
    Toy sample;
    sample.spec_fn = "(func (export \"qs_spec\") (result i32) " + spin(kTurns) + " i32.const 0)";
    double seconds = 1e9;
    for (int i = 0; i < 5; ++i) {
        const auto start = std::chrono::steady_clock::now();
        ASSERT_EQ(
            load_error(sample.build(), {.fuel_per_call = kTimed.fuel_per_call, .wall_ms = 60'000}),
            "");
        seconds = std::min(
            seconds,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
    // 上限 300 毫秒，每处占 250 毫秒：单独一处不超，两处加起来就超了。三处一共 750 毫秒，
    // 真跑的时候比量的时候快一倍，也还是超
    const std::string busy = spin(static_cast<std::uint64_t>(kTurns * 0.25 / seconds));
    Toy toy;
    toy.imports = "(func $spin " + busy + ") (start $spin)";
    toy.panic_body = busy + " i32.const 64";
    toy.spec_fn = "(func (export \"qs_spec\") (result i32) " + busy + " i32.const 0)";
    EXPECT_CONTAINS(
        load_error(toy.build(), {.fuel_per_call = kTimed.fuel_per_call, .wall_ms = 300}),
        "跑得太久");
}

// 限不限时编出来的代码不一样，算出来的必须一样：模拟盘限，回测和重放不限。
TEST(Time, TheLimitDoesNotChangeTheResult) {
    StrategyModule plain(seed()), timed(seed(), {.wall_ms = 60'000});
    double price = 100.0;
    std::size_t given = 0;
    for (int i = 0; i < 400; ++i) {
        price *= 1.0 + 0.0005 + (i % 2 == 0 ? 0.02 : -0.02);
        const auto open_time = (i + 1) * kHour - kMinute;
        const auto b = bar(1, open_time, price);
        const auto x = plain.on_bar(open_time + kMinute, {&b, 1});
        const auto y = timed.on_bar(open_time + kMinute, {&b, 1});
        ASSERT_TRUE(std::ranges::equal(x, y)) << i;
        ASSERT_EQ(plain.last_fuel_used(), timed.last_fuel_used());
        given += x.size();
    }
    EXPECT_GT(given, 0u);
}

TEST(Run, OutOfBoundsMemoryAccessTraps) {
    Toy toy;
    toy.on_bar_body = "i32.const 70000 i32.load drop i32.const 512";
    EXPECT_CONTAINS(run_error(toy), "out of bounds");
}

// panic 的文字是模块自己写的。里面夹一个 0，也不能把后面真正的原因截掉。
TEST(Run, ThePanicTextCannotHideTheReason) {
    Toy toy; // 地址 64 是 panic 缓冲区：长度 2，内容是 "\0x"
    toy.on_bar_body = "(i32.store (i32.const 64) (i32.const 2)) "
                      "(i32.store (i32.const 68) (i32.const 0x7800)) unreachable";
    EXPECT_CONTAINS(run_error(toy), "unreachable");
}

TEST(Run, GrowingMemoryPastTheLimitFails) {
    Toy toy; // memory.grow 失败返回 -1，模块把它当地址返回，宿主会发现越界
    toy.on_bar_body = "i32.const 100 memory.grow";
    EXPECT_CONTAINS(run_error(toy, {.memory_bytes = 1 << 20}), "越界");
}

// 函数表占的也是宿主的内存，而且调用之间不会还回去。
TEST(Run, GrowingATablePastTheLimitFails) {
    Toy toy;
    toy.memory += "(table $t 1 funcref)";
    toy.on_bar_body =
        "(if (i32.eq (table.grow $t (ref.null func) (i32.const 200000)) (i32.const -1)) "
        "(then unreachable)) i32.const 512";
    EXPECT_CONTAINS(run_error(toy), "unreachable");
    toy.on_bar_body = "i32.const 512";
    toy.memory = "(memory (export \"memory\") 1)(table 200000 funcref)";
    EXPECT_CONTAINS(load_error(toy.build()), "实例化失败");
}

TEST(Run, RejectsAddressesOutsideMemory) {
    Toy input;
    input.input_fn = "(func (export \"qs_input\") (param i32) (result i32) i32.const 65500)";
    EXPECT_CONTAINS(run_error(input), "输入缓冲区 的地址越界");

    Toy output;
    output.on_bar_body = "i32.const -4";
    EXPECT_CONTAINS(run_error(output), "输出 的地址越界");
}

TEST(Run, RejectsInvalidTargets) {
    Toy too_many;
    too_many.output = le32({5, 0});
    EXPECT_CONTAINS(run_error(too_many), "超过了声明的品种数");

    Toy unknown;
    unknown.output = le32({1, 0, 8, 0}) + "\\00\\00\\00\\00\\00\\00\\e0\\3f";
    EXPECT_CONTAINS(run_error(unknown), "品种 8 不在策略声明里");

    Toy too_big;
    too_big.output = le32({1, 0, 7, 0}) + "\\00\\00\\00\\00\\00\\00\\f8\\3f"; // 1.5
    EXPECT_CONTAINS(run_error(too_big), "不在 [-1, 1] 内");

    Toy nan;
    nan.output = le32({1, 0, 7, 0}) + "\\00\\00\\00\\00\\00\\00\\f8\\7f";
    EXPECT_CONTAINS(run_error(nan), "不在 [-1, 1] 内");
}

// 几个品种共用一份资金。没设的品种沿用上一次的目标，也要算进总数。
TEST(Run, RejectsTargetsThatAddUpToMoreThanTheCapital) {
    const std::string half = "\\00\\00\\00\\00\\00\\00\\e0\\3f";       // 0.5
    const std::string minus_most = "\\00\\00\\00\\00\\00\\00\\e8\\bf"; // -0.75
    Toy both;
    both.spec = le32({2, 1, 1, 2, 0, 7, 8});
    both.output = le32({2, 0, 7, 0}) + half + le32({8, 0}) + minus_most;
    EXPECT_CONTAINS(run_error(both), "加起来是 1.25");

    // 第一次只设品种 7，第二次只设品种 8：各自都合法，合起来超了
    Toy apart = both;
    apart.output = le32({1, 0, 7, 0}) + half + le32({1, 0, 8, 0}) +
                   minus_most; // 第二份输出紧跟在后面，地址 536
    apart.on_bar_body = "(i32.store (i32.const 1000) (i32.add (i32.load (i32.const 1000)) "
                        "(i32.const 1))) (select (i32.const 512) (i32.const 536) "
                        "(i32.eq (i32.load (i32.const 1000)) (i32.const 1)))";
    StrategyModule m(apart.build());
    auto b = bar(7, 0, 1.0);
    EXPECT_EQ(m.on_bar(kMinute, {&b, 1})[0].weight, 0.5);
    EXPECT_THROW(m.on_bar(2 * kMinute, {&b, 1}), StrategyError);

    Toy full = both; // 正好 1 可以
    full.output = le32({2, 0, 7, 0}) + half + le32({8, 0}) + half;
    EXPECT_EQ(run_error(full), "");
}

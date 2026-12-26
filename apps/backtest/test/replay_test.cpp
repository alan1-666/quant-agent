// 策略重放：回测时记下输入日志，再离线重放，目标仓位必须逐位一致。

#include "replay.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <tuple>

#include <gtest/gtest.h>
#include <unistd.h>
#include <wasmtime.hh>

#include "quant/core/colfile.hpp"
#include "quant/wasm/strategy_module.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::backtest;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kMin = 60'000'000'000;
constexpr int kMinutes = 10 * 24 * 60;
constexpr std::int64_t kStart = 1'767'225'600'000'000'000; // 2026-01-01 00:00 UTC

// 一个既有内部状态、又读 position_weight 的策略：
//   第 3、6、9…次调用返回空（沿用上次）；其余时候，没有持仓就要 0.5，有持仓就要当前比例的 0.99 倍。
// 内部状态是调用次数，所以重启后从头数，重放时不重建模块就会错位。
constexpr const char* kReader = R"((module (memory (export "memory") 1)
    (global $calls (mut i32) (i32.const 0))
    (data (i32.const 0) "\03\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
    (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00")
    (func (export "qs_spec") (result i32) i32.const 0)
    (func (export "qs_input") (param i32) (result i32) i32.const 128)
    (func (export "qs_panic_buf") (result i32) i32.const 64)
    (func (export "qs_on_bar") (param i32) (result i32)
        (global.set $calls (i32.add (global.get $calls) (i32.const 1)))
        ;; position_weight 在 128 + 16 + 64 = 208
        (f64.store (i32.const 528) (select
            (f64.const 0.5)
            (f64.mul (f64.load (i32.const 208)) (f64.const 0.99))
            (f64.eq (f64.load (i32.const 208)) (f64.const 0))))
        (select (i32.const 1024) (i32.const 512)
            (i32.eqz (i32.rem_u (global.get $calls) (i32.const 3)))))))";

struct World {
    fs::path root = fs::temp_directory_path() / ("quant_replay_" + std::to_string(::getpid()));
    fs::path log = root / "input.log";

    World() {
        fs::remove_all(root);
        std::vector<std::int64_t> t, o, h, l, c;
        std::vector<double> v;
        std::mt19937_64 rng(20261223);
        std::int64_t price = 5'000'000;
        for (int i = 0; i < kMinutes; ++i) {
            std::int64_t open = price;
            price += (i / 1800 % 2 ? -300 : 300) + static_cast<std::int64_t>(rng() % 20001) - 10000;
            price -= price % 10;
            t.push_back(kStart + i * kMin);
            o.push_back(open);
            c.push_back(price);
            h.push_back(std::max(open, price) + 500);
            l.push_back(std::min(open, price) - 500);
            v.push_back(1.5);
        }
        DatasetWriter bars(root / "col/binance_um/BTCUSDT/bars");
        bars.add("open_time_ns", std::span<const std::int64_t>(t));
        bars.add("open", std::span<const std::int64_t>(o));
        bars.add("high", std::span<const std::int64_t>(h));
        bars.add("low", std::span<const std::int64_t>(l));
        bars.add("close", std::span<const std::int64_t>(c));
        bars.add("volume", std::span<const double>(v));
        bars.finish();
        std::vector<std::int64_t> ft{kStart}, fr{10'000}, fp{5'000'000};
        DatasetWriter funding(root / "col/binance_um/BTCUSDT/funding");
        funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
        funding.add("rate", std::span<const std::int64_t>(fr));
        funding.add("price", std::span<const std::int64_t>(fp));
        funding.finish();
        std::ofstream(root / "refdata.json")
            << R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp","symbol":"BTCUSDT","price_exp":2,"qty_exp":3,
            "tick":"0.10","lot":"0.001","min_notional":"50","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0.0002"}]})";
    }
    ~World() { fs::remove_all(root); }

    fs::path reader() const {
        auto wasm = wasmtime::wat2wasm(kReader).unwrap();
        std::ofstream(root / "reader.wasm", std::ios::binary)
            .write(reinterpret_cast<const char*>(wasm.data()),
                   static_cast<std::streamsize>(wasm.size()));
        return root / "reader.wasm";
    }
    Params params(const fs::path& strategy) const {
        Params p;
        p.strategy = strategy;
        p.data = root / "col";
        p.refdata = root / "refdata.json";
        p.input_log = log;
        return p;
    }
};

std::vector<std::uint8_t> slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

using Key = std::tuple<std::int64_t, std::uint32_t, std::uint64_t>; // 时刻、品种、权重的位模式
std::vector<Key> keys(const std::vector<TargetChange>& list) {
    std::vector<Key> out;
    for (const auto& t : list)
        out.emplace_back(t.ts_ns, t.instrument_id, std::bit_cast<std::uint64_t>(t.weight));
    return out;
}
// 回测的 targets 只记变化；把重放的全部输出用同样的规则收一遍才能比。
std::vector<TargetChange> changes(const std::vector<TargetChange>& all) {
    std::map<std::uint32_t, double> standing;
    std::vector<TargetChange> out;
    for (const auto& t : all)
        if (auto [last, first] = standing.try_emplace(t.instrument_id, t.weight);
            first || last->second != t.weight) {
            last->second = t.weight;
            out.push_back(t);
        }
    return out;
}

// 直接驱动模块，记下每一次的原始输出。模拟交易进程：可以分成几次启动，每次先预热。
struct Live {
    fs::path log, strategy;
    std::vector<std::uint8_t> wasm = slurp(strategy);
    std::vector<TargetChange> sent;
    std::int64_t now = kStart;

    void boot(int warmup, int bars) {
        wasm::StrategyModule m(wasm);
        wasm::InputLogWriter w(log, 3, wasm);
        m.set_input_log(&w);
        now -= warmup * kMin; // 预热喂的是已经过去的线
        for (int i = 0; i < warmup + bars; ++i) {
            double held = static_cast<double>(i % 7) / 10;
            wasm::layout::BarInput bar{1, 0, now, 100, 101, 99, 100.5, 1, 0.0001, held};
            now += kMin;
            for (const auto& t : m.on_bar(now, {&bar, 1}, i < warmup))
                if (i >= warmup)
                    sent.push_back({now, t.instrument_id, t.weight});
        }
    }
};

} // namespace

TEST(Replay, SeedStrategyReplaysBitForBit) {
    World w;
    auto r = run(w.params(QUANT_SEED_WASM));
    auto again = replay(QUANT_SEED_WASM, w.log);
    EXPECT_EQ(again.header.strategy_id, 0u);
    EXPECT_EQ(again.boots, 1u);
    EXPECT_EQ(again.tail_bytes, 0u);
    ASSERT_EQ(again.calls.size(), static_cast<std::size_t>(kMinutes));
    ASSERT_GT(r.targets.size(), 50u);
    EXPECT_EQ(keys(changes(again.targets)), keys(r.targets));
}

TEST(Replay, AStrategyThatReadsItsPositionReplaysBitForBit) {
    World w;
    auto wasm = w.reader();
    auto r = run(w.params(wasm));
    ASSERT_GT(r.fills.size(), 10u); // 持仓真的在动
    auto again = replay(wasm, w.log);
    ASSERT_GT(r.targets.size(), 1000u);
    EXPECT_EQ(keys(changes(again.targets)), keys(r.targets));
    for (std::size_t i = 0; i < 9; ++i) // 第 3、6、9 次是空输出，占一次调用、不占目标
        EXPECT_EQ(again.calls[i].n_targets, i % 3 == 2 ? 0 : 1) << i;
}

// 写日志不改变回测结果。
TEST(Replay, LoggingDoesNotChangeTheBacktest) {
    World w;
    auto p = w.params(QUANT_SEED_WASM);
    auto logged = run(p);
    p.input_log.clear();
    auto plain = run(p);
    EXPECT_EQ(logged.equity, plain.equity);
    EXPECT_EQ(keys(logged.targets), keys(plain.targets));
}

TEST(Replay, RestartRebuildsTheModuleAtTheSamePlace) {
    World w;
    Live live{.log = w.log, .strategy = w.reader()};
    live.boot(0, 100);
    {
        // 第一次启动死在写日志的半路上
        std::ofstream half(w.log, std::ios::binary | std::ios::app);
        half.write("\x68\x00\x00\x00\x97\xff\xff\xff\x01\x02", 10); // 一条是 16 + 88 = 104 字节
    }
    live.boot(20, 50); // 预热 20 根，再跑 50 根
    live.boot(0, 7);

    auto r = replay(live.strategy, w.log);
    EXPECT_EQ(r.header.strategy_id, 3u);
    EXPECT_EQ(r.boots, 3u);
    ASSERT_EQ(r.calls.size(), 100u + 70u + 7u);
    EXPECT_EQ(keys(r.targets), keys(live.sent));
    EXPECT_EQ(r.calls[99].boot, 1);
    EXPECT_EQ(r.calls[100].boot, 2);
    EXPECT_EQ(r.calls[119].warmup, 1);
    EXPECT_EQ(r.calls[119].n_targets, 0); // 预热的输出不算
    EXPECT_EQ(r.calls[120].warmup, 0);
    // 100 次之后不重建的话，第二次启动的空输出会落在 101、104…，这里核对它落在重新数的位置上
    EXPECT_EQ(r.calls[100 + 20].n_targets, 0); // 第二次启动后的第 21 次调用
    EXPECT_EQ(r.calls[170 + 2].n_targets, 0);  // 第三次启动后的第 3 次
}

TEST(Replay, HalfWrittenTailIsReportedNotReplayed) {
    World w;
    Live live{.log = w.log, .strategy = w.reader()};
    live.boot(0, 10);
    fs::resize_file(w.log, fs::file_size(w.log) - 1);
    auto r = replay(live.strategy, w.log);
    EXPECT_EQ(r.calls.size(), 9u);
    EXPECT_EQ(r.tail_bytes, 8u + 104u + 8u - 1u);
}

TEST(Replay, AChangedByteOrAnotherModuleIsRefused) {
    World w;
    Live live{.log = w.log, .strategy = w.reader()};
    live.boot(0, 10);

    try {
        replay(QUANT_SEED_WASM, w.log);
        ADD_FAILURE() << "换了模块却没被发现";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("不是这个 .wasm 写的"), std::string::npos) << e.what();
    }

    // 改的是成交量的最低位：这个策略根本不看成交量，只比输出是发现不了的
    auto bytes = slurp(w.log);
    std::size_t volume = sizeof(wasm::InputLogHeader) + 16 + 8 + 16 + 48;
    ASSERT_EQ(bytes[volume + 7], 0x3f); // 1.0 的最高字节，确认找对了地方
    bytes[volume] ^= 1;
    std::ofstream(w.log, std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    EXPECT_THROW(replay(live.strategy, w.log), std::runtime_error);

    // 约定版本不同
    bytes = slurp(w.log);
    bytes[12] = 1;
    std::ofstream(w.log, std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    try {
        replay(live.strategy, w.log);
        ADD_FAILURE() << "约定版本不同却没被发现";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("约定版本是 1"), std::string::npos) << e.what();
    }
}

// 线上出过错的策略，重放时在同一处再出错，然后从下一次启动接着放。
TEST(Replay, ATrapIsReproducedAndReplayGoesOnAfterTheRestart) {
    World w;
    Live live{.log = w.log, .strategy = w.reader()};
    live.boot(0, 4);
    {
        // 当前比例 200 → 目标 198，超出 [-1, 1]，宿主判它出错
        wasm::StrategyModule m(live.wasm);
        wasm::InputLogWriter log(w.log, 3, live.wasm);
        m.set_input_log(&log);
        wasm::layout::BarInput bar{1, 0, live.now, 1, 1, 1, 1, 1, 0, 200};
        live.now += kMin;
        EXPECT_THROW(m.on_bar(live.now, {&bar, 1}), wasm::StrategyError);
    }
    live.boot(0, 4);
    auto r = replay(live.strategy, w.log);
    ASSERT_EQ(r.calls.size(), 9u);
    EXPECT_EQ(r.calls[4].n_targets, -1);
    ASSERT_EQ(r.traps.size(), 1u);
    EXPECT_EQ(r.traps[0].ts_ns, r.calls[4].ts_ns);
    EXPECT_EQ(keys(r.targets), keys(live.sent));

    write(r, w.root / "out");
    Dataset calls(w.root / "out/calls"), targets(w.root / "out/targets");
    EXPECT_EQ(calls.i64("n_targets")[4], -1);
    EXPECT_EQ(calls.i64("boot")[8], 3);
    ASSERT_EQ(targets.rows(), r.targets.size());
    EXPECT_EQ(std::bit_cast<std::uint64_t>(targets.f64("weight")[1]),
              std::bit_cast<std::uint64_t>(r.targets[1].weight));
    EXPECT_TRUE(fs::exists(w.root / "out/replay.json"));
}

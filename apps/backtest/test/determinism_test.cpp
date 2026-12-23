// 确定性验收（P0 0.9）：手算的小样例，以及跨平台的基准值。

#include "engine.hpp"

#include <cstring>
#include <fstream>
#include <iterator>
#include <random>

#include <gtest/gtest.h>
#include <unistd.h>
#include <wasmtime.hh>

#include "quant/core/colfile.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::backtest;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kMin = 60'000'000'000;
constexpr std::int64_t kStart = 1'767'225'600'000'000'000; // 2026-01-01 00:00 UTC

const char* kRefdata =
    R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp","symbol":"BTCUSDT","price_exp":2,"qty_exp":3,
    "tick":"0.10","lot":"0.001","min_notional":"50","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0.0002"}]})";

struct Dir {
    fs::path root;
    explicit Dir(const char* name)
        : root(fs::temp_directory_path() / (std::string(name) + std::to_string(::getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
        std::ofstream(root / "refdata.json") << kRefdata;
    }
    ~Dir() { fs::remove_all(root); }

    void bars(const std::vector<std::int64_t>& t, const std::vector<std::int64_t>& o,
              const std::vector<std::int64_t>& h, const std::vector<std::int64_t>& l,
              const std::vector<std::int64_t>& c) {
        std::vector<double> v(t.size(), 1.0);
        DatasetWriter w(root / "col/binance_um/BTCUSDT/bars");
        w.add("open_time_ns", std::span<const std::int64_t>(t));
        w.add("open", std::span<const std::int64_t>(o));
        w.add("high", std::span<const std::int64_t>(h));
        w.add("low", std::span<const std::int64_t>(l));
        w.add("close", std::span<const std::int64_t>(c));
        w.add("volume", std::span<const double>(v));
        w.finish();
    }
    void funding(const std::vector<std::int64_t>& t, const std::vector<std::int64_t>& rate,
                 const std::vector<std::int64_t>& price) {
        DatasetWriter w(root / "col/binance_um/BTCUSDT/funding");
        w.add("funding_time_ns", std::span<const std::int64_t>(t));
        w.add("rate", std::span<const std::int64_t>(rate));
        w.add("price", std::span<const std::int64_t>(price));
        w.finish();
    }
    Params params(const fs::path& strategy) const {
        Params p;
        p.strategy = strategy;
        p.data = root / "col";
        p.refdata = root / "refdata.json";
        return p;
    }
};

Money usd(const char* text) {
    return *parse_fixed(text, kMoneyExp);
}

// FNV-1a：把一串字节压成一个 64 位数。只用来比较「是不是同一串字节」。
std::uint64_t fnv(const void* data, std::size_t size, std::uint64_t h = 14695981039346656037ull) {
    auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
std::uint64_t fnv_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), {}};
    EXPECT_FALSE(bytes.empty()) << p;
    return fnv(bytes.data(), bytes.size());
}

} // namespace

// ---- 手算的小样例 ----
//
// 策略：最简单的一个模块，每分钟都说「品种 1 的目标是 +50%」。资金 1 万、1 倍杠杆、直接吃单。
// 吃单费 0.05%，滑点 0.02%。行情 4 分钟：
//
//   分钟  开盘     收盘     发生了什么
//   0    50000    50000    策略第一次给目标：5000 美元 ÷ 50000 = 0.100 个 → 发买单
//   1    50000    50000    买单按开盘价加滑点成交：50000 × 1.0002 = 50010.00
//                            名义 5001.00，手续费 5001 × 0.0005 = 2.5005
//                            这一分钟结束时结资金费：0.1 × 50000 × 0.0001 = 0.5
//                            现金 = 10000 − 5001 − 2.5005 − 0.5 = 4995.9995，权益 = 现金 + 0.1 ×
//                            50000 = 9995.9995
//   2    50000    51000    价格涨了，持仓值 5100，超过目标的 5000。新目标 = 5000 ÷ 51000 = 0.098
//   个（往 0 取整）
//                            差 0.002 个 = 102 美元，超过阈值 → 发卖单。权益 = 4995.9995 + 5100 =
//                            10095.9995
//   3    51000    51000    卖单成交：51000 × 0.9998 = 50989.80，名义 101.9796，手续费 0.0509898
//                            现金 = 4995.9995 + 101.9796 − 0.0509898 = 5097.9281102
//                            权益 = 5097.9281102 + 0.098 × 51000 = 10095.9281102
TEST(HandComputed, FourMinuteBacktestMatchesPenAndPaper) {
    Dir d("quant_hand_");
    d.bars(
        {kStart, kStart + kMin, kStart + 2 * kMin, kStart + 3 * kMin},
        {5'000'000, 5'000'000, 5'000'000, 5'100'000}, {5'000'000, 5'000'000, 5'100'000, 5'100'000},
        {5'000'000, 5'000'000, 5'000'000, 5'100'000}, {5'000'000, 5'000'000, 5'100'000, 5'100'000});
    d.funding({kStart + 2 * kMin}, {10'000}, {5'000'000});
    // 声明：约定版本 1、1 分钟线、回看 1 根、一个品种（编号 1）。输出永远是「品种 1 → 0.5」。
    auto wasm = wasmtime::wat2wasm(R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\e0\3f")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_on_bar") (param i32) (result i32) i32.const 512)
        (func (export "qs_panic_buf") (result i32) i32.const 64)))")
                    .unwrap();
    std::ofstream(d.root / "half.wasm", std::ios::binary)
        .write(reinterpret_cast<const char*>(wasm.data()),
               static_cast<std::streamsize>(wasm.size()));

    auto p = d.params(d.root / "half.wasm");
    p.algo = oms::Algo::Immediate;
    auto r = run(p);

    ASSERT_EQ(r.equity.size(), 4u);
    EXPECT_EQ(r.equity[0], usd("10000"));
    EXPECT_EQ(r.equity[1], usd("9995.9995"));
    EXPECT_EQ(r.equity[2], usd("10095.9995"));
    EXPECT_EQ(r.equity[3], usd("10095.9281102"));

    // 策略每分钟都给 0.5，目标没变过，所以只记一条
    ASSERT_EQ(r.targets.size(), 1u);
    EXPECT_EQ(r.targets[0].ts_ns, kStart + kMin);
    EXPECT_EQ(r.targets[0].instrument_id, 1u);
    EXPECT_EQ(r.targets[0].weight, 0.5);

    ASSERT_EQ(r.fills.size(), 2u);
    EXPECT_EQ(r.fills[0].side, Side::Buy);
    EXPECT_EQ(r.fills[0].price, 5'001'000); // 50010.00
    EXPECT_EQ(r.fills[0].qty, 100);         // 0.100
    EXPECT_EQ(r.fills[0].fee, usd("2.5005"));
    EXPECT_EQ(r.fills[0].ts_ns, kStart + kMin); // 第 1 分钟的开盘
    EXPECT_EQ(r.fills[1].side, Side::Sell);
    EXPECT_EQ(r.fills[1].price, 5'098'980); // 50989.80
    EXPECT_EQ(r.fills[1].qty, 2);           // 0.002
    EXPECT_EQ(r.fills[1].fee, usd("0.0509898"));
    EXPECT_EQ(r.fills[1].ts_ns, kStart + 3 * kMin);

    EXPECT_EQ(r.fees, usd("2.5514898"));
    EXPECT_EQ(r.funding, usd("0.5"));
    EXPECT_EQ(r.traded_notional, usd("5102.9796"));
    EXPECT_EQ(r.taker_fills, 2u);
    EXPECT_EQ(r.risk_rejects, 0u);
    EXPECT_EQ(r.metrics.total_return, 10095.9281102 / 10000.0 - 1.0);
}

// ---- 跨平台的基准值 ----
//
// 真实的种子策略，20 天的合成行情（价格只用整数运算生成，哪台机器上都一样）。
// 下面这些数是在 Mac（arm64）上跑出来后写死的。CI 在 Linux（x86-64）上跑同一个测试，
// 得到的每个整数、每个浮点数的每一位、每个输出文件的每个字节都必须相同。
TEST(CrossPlatform, SeedStrategyBacktestMatchesTheCommittedBaseline) {
    Dir d("quant_xplat_");
    {
        std::vector<std::int64_t> t, o, h, l, c, ft, fr, fp;
        std::mt19937_64 rng(20261218); // 标准规定了这个生成器的输出序列，各平台一致
        std::int64_t price = 5'000'000;
        for (int i = 0; i < 20 * 24 * 60; ++i) {
            std::int64_t open = price;
            std::int64_t drift = ((i / 60 / 30) % 2 == 0) ? 300 : -300;
            price += drift + static_cast<std::int64_t>(rng() % 4001) - 2000;
            price -= price % 10;
            t.push_back(kStart + i * kMin);
            o.push_back(open);
            c.push_back(price);
            h.push_back(std::max(open, price) + 500);
            l.push_back(std::min(open, price) - 500);
            if (i % 480 == 0) {
                ft.push_back(kStart + i * kMin);
                fr.push_back(i % 960 == 0 ? 10'000 : -5'000);
                fp.push_back(open);
            }
        }
        d.bars(t, o, h, l, c);
        d.funding(ft, fr, fp);
    }
    auto p = d.params(QUANT_SEED_WASM);
    auto r = run(p);
    write(r, p, d.root / "out");

    std::uint64_t fills_hash = 14695981039346656037ull;
    for (const auto& f : r.fills) {
        std::int64_t row[] = {f.ts_ns,    f.instrument_id, f.side == Side::Buy ? 1 : -1,
                              f.is_maker, f.price,         f.qty,
                              f.fee};
        fills_hash = fnv(row, sizeof row, fills_hash);
    }
    const Metrics& m = r.metrics;
    double doubles[] = {
        m.total_return, m.annual_return_arithmetic, m.volatility, m.sharpe, m.sortino,
        m.max_drawdown, r.turnover_per_year};

    // 想更新基准值时把这里打开，跑一次，把输出抄到下面。
    if (false) {
        std::printf("final %lld fees %lld funding %lld fills %zu\n",
                    static_cast<long long>(r.final_equity), static_cast<long long>(r.fees),
                    static_cast<long long>(r.funding), r.fills.size());
        std::printf("equity %lluull fills %lluull doubles %lluull json %lluull\n",
                    static_cast<unsigned long long>(fnv(r.equity.data(), r.equity.size() * 8)),
                    static_cast<unsigned long long>(fills_hash),
                    static_cast<unsigned long long>(fnv(doubles, sizeof doubles)),
                    static_cast<unsigned long long>(fnv_file(d.root / "out/result.json")));
    }

    EXPECT_EQ(r.final_equity, 572'385'387'236);
    EXPECT_EQ(r.fees, 6'380'067'290);
    EXPECT_EQ(r.funding, -349'524'526);
    EXPECT_EQ(r.fills.size(), 161u);
    EXPECT_EQ(fnv(r.equity.data(), r.equity.size() * 8), 6357022942457532614ull)
        << "每分钟的权益曲线";
    EXPECT_EQ(fills_hash, 18424121743065676439ull) << "成交明细";
    EXPECT_EQ(fnv(doubles, sizeof doubles), 392335275363046783ull) << "绩效指标的每一位";
    EXPECT_EQ(fnv_file(d.root / "out/result.json"), 12406924412828521924ull)
        << "result.json 的每个字节";
}

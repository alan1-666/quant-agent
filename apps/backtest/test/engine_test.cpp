#include "engine.hpp"
#include "quant/wasm/strategy_module.hpp"

#include <fstream>
#include <iterator>
#include <random>

#include <gtest/gtest.h>
#include <unistd.h>

#include "quant/core/colfile.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::backtest;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kMin = 60'000'000'000, kHour = 60 * kMin;
constexpr int kMinutes = 20 * 24 * 60;                     // 20 天
constexpr std::int64_t kStart = 1'767'225'600'000'000'000; // 2026-01-01 00:00 UTC

// 造一份数据：价格随机游走（只用整数运算，哪台机器上都一样），每 8 小时一次资金费。
struct World {
    fs::path root = fs::temp_directory_path() / ("quant_bt_" + std::to_string(::getpid()));
    std::vector<std::int64_t> close;

    World() {
        fs::remove_all(root);
        std::vector<std::int64_t> t, o, h, l, c, ft, fr;
        std::vector<double> v;
        std::mt19937_64 rng(20261218);
        std::int64_t price = 5'000'000; // 50000.00
        for (int i = 0; i < kMinutes; ++i) {
            std::int64_t open = price;
            // 每小时换一次漂移方向，制造一些趋势；每分钟再加一点噪声
            std::int64_t drift = ((i / 60 / 30) % 2 == 0) ? 300 : -300;
            price += drift + static_cast<std::int64_t>(rng() % 4001) - 2000;
            price -= price % 10; // tick 0.10
            t.push_back(kStart + i * kMin);
            o.push_back(open);
            c.push_back(price);
            h.push_back(std::max(open, price) + 500);
            l.push_back(std::min(open, price) - 500);
            v.push_back(1.5);
            if (i % 480 == 0) {
                ft.push_back(kStart + i * kMin);
                fr.push_back(i % 960 == 0 ? 10'000 : -5'000);
            }
        }
        close = c;
        DatasetWriter bars(root / "col/binance_um/BTCUSDT/bars");
        bars.add("open_time_ns", std::span<const std::int64_t>(t));
        bars.add("open", std::span<const std::int64_t>(o));
        bars.add("high", std::span<const std::int64_t>(h));
        bars.add("low", std::span<const std::int64_t>(l));
        bars.add("close", std::span<const std::int64_t>(c));
        bars.add("volume", std::span<const double>(v));
        bars.finish();
        DatasetWriter funding(root / "col/binance_um/BTCUSDT/funding");
        funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
        funding.add("rate", std::span<const std::int64_t>(fr));
        funding.finish();
        std::ofstream(root / "refdata.json")
            << R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp","symbol":"BTCUSDT","price_exp":2,"qty_exp":3,
            "tick":"0.10","lot":"0.001","min_notional":"50","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0.0002"}]})";
    }
    ~World() { fs::remove_all(root); }

    Params params() const {
        Params p;
        p.strategy = QUANT_SEED_WASM;
        p.data = root / "col";
        p.refdata = root / "refdata.json";
        return p;
    }
};

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

} // namespace

TEST(Engine, RunsTheSeedStrategyAndTradesOnlyAfterWarmup) {
    World w;
    auto r = run(w.params());
    EXPECT_EQ(r.bars, static_cast<std::size_t>(kMinutes));
    EXPECT_EQ(r.first_ns, kStart);
    EXPECT_EQ(r.last_ns, kStart + kMinutes * kMin);
    EXPECT_EQ(r.equity.size(), r.bars);
    ASSERT_GT(r.fills.size(), 10u);
    // 种子策略要攒够 168 根小时线才有第一个目标，之后的订单最早在下一分钟成交
    EXPECT_GE(r.fills.front().ts_ns, kStart + 168 * kHour);
    EXPECT_EQ(r.equity[168 * 60 - 1], r.initial); // 在那之前权益一动不动
    EXPECT_EQ(r.risk_rejects, 0u);
    EXPECT_TRUE(r.ended_active);
    EXPECT_GT(r.maker_fills, 0u);
}

// 用成交明细自己把账重算一遍，必须和引擎报的期末权益一分不差：
//   期末权益 = 初始资金 + Σ卖出金额 − Σ买入金额 − 手续费 − 资金费 + 期末持仓 × 最后收盘价
TEST(Engine, FinalEquityCanBeRebuiltFromTheFills) {
    World w;
    auto r = run(w.params());
    Money cash = r.initial;
    std::int64_t position = 0;
    Money fees = 0, traded = 0;
    for (const auto& f : r.fills) {
        Money value = notional(f.price, 2, f.qty, 3);
        bool buy = f.side == Side::Buy;
        cash += buy ? -value : value;
        position += buy ? f.qty : -f.qty;
        fees += f.fee;
        traded += value;
    }
    EXPECT_EQ(fees, r.fees);
    EXPECT_EQ(traded, r.traded_notional);
    EXPECT_NE(r.funding, 0);
    EXPECT_EQ(cash - fees - r.funding + notional(w.close.back(), 2, position, 3), r.final_equity);
    EXPECT_EQ(r.maker_fills + r.taker_fills, r.fills.size());
}

TEST(Engine, SameInputsGiveByteIdenticalOutputs) {
    World w;
    auto a = run(w.params());
    auto b = run(w.params());
    write(a, w.params(), w.root / "out_a");
    write(b, w.params(), w.root / "out_b");
    for (const char* file : {"result.json", "equity/equity.bin", "equity/time_ns.bin",
                             "fills/price.bin", "fills/ts_ns.bin", "fills/fee.bin"}) {
        auto bytes = slurp(w.root / "out_a" / file);
        EXPECT_FALSE(bytes.empty()) << file;
        EXPECT_EQ(bytes, slurp(w.root / "out_b" / file)) << file;
    }
    EXPECT_NE(slurp(w.root / "out_a/result.json").find("\"sharpe\""), std::string::npos);
}

// 价格是从别的场所借来的，结果里必须写明；自己的价格不多写这一项。
TEST(Engine, BorrowedPricesAreLabelledInTheResult) {
    World w;
    write(run(w.params()), w.params(), w.root / "own");
    EXPECT_EQ(slurp(w.root / "own/result.json").find("price_proxy"), std::string::npos);

    auto text = slurp(w.root / "refdata.json");
    text.replace(text.find("\"tick\""), 0, R"("price_from":"elsewhere/BTC",)");
    std::ofstream(w.root / "refdata.json", std::ios::trunc) << text;
    write(run(w.params()), w.params(), w.root / "borrowed");
    auto result = slurp(w.root / "borrowed/result.json");
    EXPECT_NE(result.find("price_proxy"), std::string::npos);
    EXPECT_NE(result.find("elsewhere/BTC"), std::string::npos);
}

TEST(Engine, CostsOnlyEverHurt) {
    World w;
    auto base = run(w.params());
    auto p = w.params();
    p.fee_mult_bp = 20'000;
    p.slip_mult_bp = 20'000;
    auto doubled = run(p);
    p.algo = oms::Algo::Immediate; // 全部吃单：付的手续费和滑点更多
    auto taker = run(p);
    EXPECT_GT(doubled.fees, base.fees);
    EXPECT_EQ(taker.maker_fills, 0u);
    EXPECT_GT(taker.taker_fills, 0u);
}

TEST(Engine, HonoursTheTimeRange) {
    World w;
    auto p = w.params();
    p.from_ns = kStart + 2 * 24 * kHour;
    p.to_ns = kStart + 12 * 24 * kHour;
    auto r = run(p);
    EXPECT_EQ(r.bars, 10u * 24 * 60);
    EXPECT_EQ(r.first_ns, p.from_ns);
    EXPECT_EQ(r.last_ns, p.to_ns);
    EXPECT_EQ(r.metrics.days, 10);
}

TEST(Engine, FailsClearlyOnBadInputs) {
    World w;
    auto p = w.params();
    p.from_ns = kStart + 100 * 24 * kHour; // 数据之外
    EXPECT_THROW(run(p), std::runtime_error);

    p = w.params();
    p.strategy = w.root / "nope.wasm";
    EXPECT_THROW(run(p), std::runtime_error);

    p = w.params();
    std::ofstream(w.root / "empty.json") << R"({"instruments":[]})";
    p.refdata = w.root / "empty.json";
    EXPECT_THROW(run(p), std::runtime_error); // 策略要的品种 refdata 里没有
}

// ---- 池子 ----

namespace {

// 价格一路上涨的池子：种子策略只会做多。down = true 时一路下跌，它会想做空。
struct PoolWorld {
    fs::path root;
    std::int64_t last_close = 0;

    explicit PoolWorld(bool down = false, bool broken_open = false) {
        root = fs::temp_directory_path() / ("quant_pool_" + std::to_string(::getpid()));
        fs::remove_all(root);
        constexpr int n = 12 * 24 * 60;
        std::vector<std::int64_t> t, o, h, l, c, gas;
        std::vector<double> v, liq;
        std::mt19937_64 rng(20261222);
        std::int64_t price = 30'000'000; // 3000.0000
        for (int i = 0; i < n; ++i) {
            std::int64_t open = price;
            price += (down ? -400 : 400) + static_cast<std::int64_t>(rng() % 20'001) - 10'000;
            t.push_back(kStart + i * kMin);
            o.push_back(open + (broken_open && i == 5000));
            c.push_back(price);
            h.push_back(std::max(open, price));
            l.push_back(std::min(open, price));
            v.push_back(1.0);
            liq.push_back(4e18 + static_cast<double>(rng() % 1000) * 1e15);
            gas.push_back(10'000'000 + static_cast<std::int64_t>(rng() % 1'000'000));
        }
        last_close = price;
        DatasetWriter bars(root / "col/uniswap_v3_arb/WETHUSDC_500/bars");
        bars.add("open_time_ns", std::span<const std::int64_t>(t));
        bars.add("open", std::span<const std::int64_t>(o));
        bars.add("high", std::span<const std::int64_t>(h));
        bars.add("low", std::span<const std::int64_t>(l));
        bars.add("close", std::span<const std::int64_t>(c));
        bars.add("volume", std::span<const double>(v));
        bars.add("liquidity", std::span<const double>(liq));
        bars.add("gas_price_wei", std::span<const std::int64_t>(gas));
        bars.finish();
        // 编号用 1：种子策略认的是 1
        std::ofstream(root / "refdata.json")
            << R"({"instruments":[{"id":1,"venue":"uniswap_v3_arb","kind":"spot",
            "symbol":"WETHUSDC_500","price_exp":4,"qty_exp":4,"tick":"0.0001","lot":"0.0001",
            "min_notional":"1","maker_fee":"0","taker_fee":"0.0005","slippage":"0",
            "pool":{"base_decimals":18,"quote_decimals":6,"gas_units":300000,"max_impact":"0.001"}}]})";
    }
    ~PoolWorld() { fs::remove_all(root); }

    Params params() const {
        Params p;
        p.strategy = QUANT_SEED_WASM;
        p.data = root / "col";
        p.refdata = root / "refdata.json";
        return p;
    }
};

} // namespace

TEST(Engine, PoolAccountsCanBeRebuiltFromTheFills) {
    PoolWorld w;
    auto r = run(w.params());
    ASSERT_GT(r.fills.size(), 3u);
    EXPECT_TRUE(r.pool);
    EXPECT_EQ(r.maker_fills, 0u);
    EXPECT_EQ(r.funding, 0);
    EXPECT_GT(r.gas, 0);
    EXPECT_EQ(r.impact_rejects + r.risk_rejects + r.venue_rejects, 0u);
    Money cash = r.initial, fees = 0;
    std::int64_t position = 0;
    for (const auto& f : r.fills) {
        Money value = notional(f.price, 4, f.qty, 4);
        cash += (f.side == Side::Buy ? -value : value) - f.fee;
        fees += f.fee;
        position += f.side == Side::Buy ? f.qty : -f.qty;
        EXPECT_GE(position, 0);
        EXPECT_GE(cash, 0);
    }
    // 回滚的那几笔没有成交明细，它们的 gas 只在总数里
    Money reverted = r.fees - fees;
    EXPECT_EQ(reverted > 0, r.reverts > 0);
    EXPECT_EQ(cash - reverted + notional(w.last_close, 4, position, 4), r.final_equity);
}

TEST(Engine, ShortingAPoolIsAStrategyError) {
    PoolWorld w(true);
    EXPECT_THROW(run(w.params()), quant::wasm::StrategyError);
}

TEST(Engine, PoolRefusesLeverageAndInconsistentBars) {
    PoolWorld w;
    auto p = w.params();
    p.leverage_bp = 20'000;
    EXPECT_THROW(run(p), std::invalid_argument);
    PoolWorld broken(false, true);
    EXPECT_THROW(run(broken.params()), std::runtime_error);
}

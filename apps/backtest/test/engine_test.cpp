#include "engine.hpp"
#include "quant/wasm/strategy_module.hpp"
#include "strategy_host.hpp"

#include <algorithm>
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

constexpr std::int64_t kMin = 60'000'000'000, kHour = 60 * kMin;
constexpr int kMinutes = 20 * 24 * 60;                     // 20 天
constexpr std::int64_t kStart = 1'767'225'600'000'000'000; // 2026-01-01 00:00 UTC

// 造一份数据：价格随机游走（只用整数运算，哪台机器上都一样），每 8 小时一次资金费。
struct World {
    fs::path root = fs::temp_directory_path() / ("quant_bt_" + std::to_string(::getpid()));
    std::vector<std::int64_t> close;

    World() {
        fs::remove_all(root);
        std::vector<std::int64_t> t, o, h, l, c, ft, fr, fp;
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
                fp.push_back(open);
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
        funding.add("price", std::span<const std::int64_t>(fp));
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

// ---- 几个品种，数据对不齐 ----

namespace {

constexpr int kListed = 3 * 24 * 60;                        // 第二个品种晚 3 天上市
constexpr int kDelisted = 19 * 24 * 60;                     // 早 1 天结束
constexpr int kHole = (10 * 24 + 15) * 60, kHoleLen = 120;  // 中间缺 2 小时，里面有一次资金费
constexpr int kAway = 13 * 24 * 60, kAwayLen = 3 * 24 * 60; // 有 3 天不在名单里

// 两个品种，每 30 分钟在 {0.5, -0.5} 和 {-0.25, 0.5} 之间切换一次目标。
std::vector<std::uint8_t> flip_flop(bool rolling) {
    std::string text = R"((module (memory (export "memory") 1)
      (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\02\00\00\00\0R\00\00\00\01\00\00\00\02\00\00\00")
      (data (i32.const 512) "\02\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\e0\3f\02\00\00\00\00\00\00\00\00\00\00\00\00\00\e0\bf")
      (data (i32.const 600) "\02\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\d0\bf\02\00\00\00\00\00\00\00\00\00\00\00\00\00\e0\3f")
      (func (export "qs_spec") (result i32) i32.const 0)
      (func (export "qs_input") (param i32) (result i32) i32.const 128)
      (func (export "qs_panic_buf") (result i32) i32.const 64)
      (func (export "qs_on_bar") (param i32) (result i32)
        (i32.store (i32.const 1000) (i32.add (i32.load (i32.const 1000)) (i32.const 1)))
        (select (i32.const 512) (i32.const 600)
          (i32.and (i32.div_u (i32.load (i32.const 1000)) (i32.const 30)) (i32.const 1))))))";
    text[text.find('R')] = rolling ? '1' : '0';
    return wasmtime::wat2wasm(text).unwrap();
}

struct PairWorld : World {
    std::vector<std::int64_t> t2, c2, fp; // fp：每次资金费的结算价格，故意和成交价不一样

    // rolling：声明成员会变，另外中间有 3 天不在名单里（没有数据）
    explicit PairWorld(bool rolling = false) {
        std::vector<std::int64_t> o, h, l, ft, fr;
        std::vector<double> v;
        std::mt19937_64 rng(20261223);
        std::int64_t price = 30'000'000;                  // 3000.0000
        for (int i = kListed; i <= kDelisted; i += 480) { // 结束那一刻也有一次
            ft.push_back(kStart + i * kMin);
            fr.push_back(i % 960 == 0 ? 10'000 : -5'000);
            fp.push_back(31'000'000 + i);
        }
        for (int i = kListed; i < kDelisted; ++i) {
            if (rolling && i >= kAway && i < kAway + kAwayLen)
                continue;
            if (i >= kHole && i < kHole + kHoleLen) {
                price += 25'000; // 缺数据的两小时里涨了 10%
                continue;
            }
            std::int64_t open = price;
            price += static_cast<std::int64_t>(rng() % 20'001) - 10'000;
            t2.push_back(kStart + i * kMin);
            o.push_back(open);
            c2.push_back(price);
            h.push_back(std::max(open, price) + 3'000);
            l.push_back(std::min(open, price) - 3'000);
            v.push_back(1.0);
        }
        DatasetWriter bars(root / "col/binance_um/ETH/bars");
        bars.add("open_time_ns", std::span<const std::int64_t>(t2));
        bars.add("open", std::span<const std::int64_t>(o));
        bars.add("high", std::span<const std::int64_t>(h));
        bars.add("low", std::span<const std::int64_t>(l));
        bars.add("close", std::span<const std::int64_t>(c2));
        bars.add("volume", std::span<const double>(v));
        bars.finish();
        DatasetWriter funding(root / "col/binance_um/ETH/funding");
        funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
        funding.add("rate", std::span<const std::int64_t>(fr));
        funding.add("price", std::span<const std::int64_t>(fp));
        funding.finish();
        auto text = slurp(root / "refdata.json");
        text.replace(text.rfind("]}"), 0,
                     R"(,{"id":2,"venue":"binance_um","kind":"perp","symbol":"ETH","price_exp":4,
            "qty_exp":4,"tick":"0.0001","lot":"0.0001","min_notional":"10","maker_fee":"0.00015",
            "taker_fee":"0.00045","slippage":"0.0002"})");
        std::ofstream(root / "refdata.json", std::ios::trunc) << text;
        auto wasm = flip_flop(rolling);
        std::ofstream(root / "pair.wasm", std::ios::binary)
            .write(reinterpret_cast<const char*>(wasm.data()),
                   static_cast<std::streamsize>(wasm.size()));
    }
    Params params() const {
        auto p = World::params();
        p.strategy = root / "pair.wasm";
        return p;
    }
};

} // namespace

// 一个账户只在一个场所。跨场所的策略回测放行，实盘上却配不出账户，前面几周的研究就白做了。
// 现货和永续混用也在这里拦住：它们一定不在同一个场所。
TEST(Engine, AStrategyMayOnlyUseOneVenue) {
    PairWorld w;
    const auto text = slurp(w.params().strategy);
    const std::vector<std::uint8_t> wasm(text.begin(), text.end());
    auto refdata = load_refdata(w.params().refdata);
    EXPECT_NO_THROW(StrategyHost(wasm, refdata));
    for (const auto& [venue, kind] :
         {std::pair{"hyperliquid", Kind::Perp}, std::pair{"uniswap_v3_arb", Kind::Spot}}) {
        refdata[1].venue = venue;
        refdata[1].kind = kind;
        try {
            StrategyHost(wasm, refdata);
            ADD_FAILURE() << venue << " 没有被拒绝";
        } catch (const wasm::StrategyError& e) { // 退出码 4：策略自己的错
            const std::string why = e.what();
            for (const std::string part : {"binance_um", venue})
                EXPECT_NE(why.find(part), std::string::npos) << why;
        }
    }
}

TEST(Engine, RunsOnlyTheSharedPeriodAndTreatsAHoleAsATradingHalt) {
    PairWorld w;
    auto r = run(w.params());
    EXPECT_EQ(r.first_ns, kStart + kListed * kMin);
    EXPECT_EQ(r.last_ns, kStart + kDelisted * kMin);
    EXPECT_EQ(r.bars, static_cast<std::size_t>(kDelisted - kListed)); // 缺的那段，另一个品种照跑
    ASSERT_EQ(r.missing_minutes.size(), 1u);
    EXPECT_EQ(r.missing_minutes.at("ETH"), static_cast<std::size_t>(kHoleLen));

    std::int64_t hole = kStart + kHole * kMin, back = hole + kHoleLen * kMin;
    std::size_t first_in_hole = 0, second_after = 0;
    for (const auto& f : r.fills) {
        bool inside = f.ts_ns > hole && f.ts_ns < back;
        first_in_hole += inside && f.instrument_id == 1;
        second_after += f.ts_ns > back && f.instrument_id == 2;
        EXPECT_FALSE(inside && f.instrument_id == 2);
    }
    EXPECT_GT(first_in_hole, 0u);
    EXPECT_GT(second_after, 50u); // 数据回来以后接着交易
    ASSERT_EQ(r.reject_reasons.size(), 1u);
    EXPECT_EQ(r.reject_reasons[0].first, "stale_market_data");
    EXPECT_TRUE(r.ended_active);

    write(r, w.params(), w.root / "out");
    EXPECT_NE(slurp(w.root / "out/result.json").find("\"missing_minutes\""), std::string::npos);
}

// 成员会变：从第一个品种上线跑到最后一个下线；品种 2 晚上线、中间离开 3 天、提前下线。
TEST(Engine, MembersComeAndGoAndLeaveWithNoPosition) {
    PairWorld w(true);
    auto r = run(w.params());
    EXPECT_TRUE(r.rolling);
    EXPECT_EQ(r.first_ns, kStart);
    EXPECT_EQ(r.last_ns, kStart + kMinutes * kMin);
    EXPECT_EQ(r.bars, static_cast<std::size_t>(kMinutes));
    ASSERT_EQ(r.missing_minutes.size(), 1u); // 两小时的洞算缺，离开的 3 天不算
    EXPECT_EQ(r.missing_minutes.at("ETH"), static_cast<std::size_t>(kHoleLen));
    EXPECT_EQ(r.close_outs, 2u);
    EXPECT_TRUE(r.ended_active);

    std::int64_t left = kStart + kAway * kMin, back = left + kAwayLen * kMin;
    std::int64_t gone = kStart + kDelisted * kMin;
    std::int64_t position = 0, position1 = 0;
    std::size_t before = 0, after = 0, one_alone = 0;
    Money cash = r.initial;
    for (const auto& f : r.fills) {
        bool eth = f.instrument_id == 2;
        std::int64_t signed_qty = f.side == Side::Buy ? f.qty : -f.qty;
        cash +=
            (f.side == Side::Buy ? -1 : 1) * notional(f.price, eth ? 4 : 2, f.qty, eth ? 4 : 3) -
            f.fee;
        one_alone += !eth && f.ts_ns < kStart + kListed * kMin;
        if (!eth) {
            position1 += signed_qty;
            continue;
        }
        EXPECT_GE(f.ts_ns, kStart + kListed * kMin);
        EXPECT_TRUE(f.ts_ns <= left || f.ts_ns > back) << (f.ts_ns - kStart) / kMin;
        EXPECT_LE(f.ts_ns, gone);
        before += f.ts_ns < left;
        after += f.ts_ns > back;
        position += signed_qty;
        if (f.ts_ns == left || f.ts_ns == gone) { // 离开的那一刻：吃单平掉，价格比收盘价差
            std::int64_t close = w.c2[static_cast<std::size_t>(
                std::lower_bound(w.t2.begin(), w.t2.end(), f.ts_ns - kMin) - w.t2.begin())];
            if (!f.is_maker) {
                EXPECT_EQ(position, 0);
                EXPECT_TRUE(f.side == Side::Buy ? f.price > close : f.price < close);
            }
        }
    }
    EXPECT_GT(one_alone, 10u); // 品种 2 上线之前，品种 1 已经在交易
    EXPECT_GT(before, 50u);
    EXPECT_GT(after, 20u);
    EXPECT_EQ(position, 0);
    EXPECT_EQ(cash - r.funding + notional(w.close.back(), 2, position1, 3), r.final_equity);

    write(r, w.params(), w.root / "out");
    EXPECT_NE(slurp(w.root / "out/result.json").find("\"close_outs\": 2"), std::string::npos);
}

// 两个品种共用一个现金账户，仍然能从成交明细一分不差地重算出来。资金费也独立重算，
// 用的是结算价格，不是成交价；缺数据那两小时里的一次照样结。
TEST(Engine, TwoInstrumentAccountsCanBeRebuiltFromTheFills) {
    PairWorld w;
    auto r = run(w.params());
    Money cash = r.initial, funding = 0;
    for (std::uint32_t id : {1u, 2u}) {
        int pe = id == 1 ? 2 : 4, qe = id == 1 ? 3 : 4;
        auto close_before = [&](std::int64_t at) { // 在 at 或之前收盘的最后一根
            if (id == 1)
                return w.close[static_cast<std::size_t>((at - kStart) / kMin - 1)];
            auto it = std::upper_bound(w.t2.begin(), w.t2.end(), at - kMin);
            return w.c2[static_cast<std::size_t>(it - w.t2.begin()) - 1];
        };
        // 挂单成交记在那一分钟的收盘时刻，先于同一时刻的资金费；吃单成交记在开盘时刻，晚于它
        auto position_before = [&](std::int64_t at) {
            std::int64_t q = 0;
            for (const auto& f : r.fills)
                if (f.instrument_id == id && (f.ts_ns < at || (f.ts_ns == at && f.is_maker)))
                    q += f.side == Side::Buy ? f.qty : -f.qty;
            return q;
        };
        for (const auto& f : r.fills)
            if (f.instrument_id == id) {
                Money value = notional(f.price, pe, f.qty, qe);
                cash += (f.side == Side::Buy ? -value : value) - f.fee;
            }
        for (int i = kListed + 480; i <= kDelisted; i += 480) {
            std::int64_t at = kStart + i * kMin;
            std::int64_t price = id == 1 ? close_before(at) // 造数据时就是这么写的
                                         : w.fp[static_cast<std::size_t>((i - kListed) / 480)];
            Money value = notional(price, pe, position_before(at), qe);
            funding += mul_div_round(value, i % 960 == 0 ? 10'000 : -5'000, kMoneyOne);
        }
        cash += notional(close_before(r.last_ns), pe, position_before(INT64_MAX), qe);
    }
    EXPECT_EQ(funding, r.funding);
    EXPECT_EQ(cash - funding, r.final_equity);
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

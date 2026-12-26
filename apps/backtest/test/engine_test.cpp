#include "engine.hpp"
#include "quant/wasm/strategy_module.hpp"
#include "strategy_host.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>
#include <wasmtime.hh>

#include "quant/core/colfile.hpp"
#include "quant/core/refdata.hpp"
#include "quant/wasm/input_log.hpp"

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
      (data (i32.const 0) "\03\00\00\00\01\00\00\00\01\00\00\00\02\00\00\00\0R\00\00\00\01\00\00\00\02\00\00\00")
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

// ---- 名单：refdata 里的 members ----

namespace {

constexpr std::int64_t at(int minute) {
    return kStart + minute * kMin;
}

// 给 ETH 加上成员段。
std::string with_members(std::string text, const std::string& members) {
    return text.insert(text.find("\"tick\"", text.find("ETH")), "\"members\":" + members + ",");
}
std::string json_of(const std::vector<Member>& members) {
    std::string out;
    for (const auto& m : members)
        out += (out.empty() ? "[[" : ",[") + std::to_string(m.start_ns) + "," +
               (m.end_ns == INT64_MAX ? "null" : std::to_string(m.end_ns)) + "]";
    return out + "]";
}
void put(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// 列文件只留名单里的那几段，和 research/align/fetch.py 切出来的一样。资金费多留离开那一刻的一次。
void cut(const fs::path& dir, const std::vector<Member>& members) {
    for (const auto& [name, time, tail] :
         {std::tuple{"bars", "open_time_ns", 0}, {"funding", "funding_time_ns", 1}}) {
        {
            Dataset in(dir / name);
            DatasetWriter out(dir / "cut" / name);
            const auto t = in.i64(time);
            auto copy = [&](const char* column, auto values) {
                std::vector<typename decltype(values)::value_type> kept;
                for (std::size_t i = 0; i < t.size(); ++i)
                    if (std::ranges::any_of(members, [&](const Member& m) {
                            return m.start_ns <= t[i] && t[i] < m.end_ns + tail;
                        }))
                        kept.push_back(values[i]);
                out.add(column, std::span<const typename decltype(values)::value_type>(kept));
            };
            for (const char* c : {"open_time_ns", "open", "high", "low", "close", "funding_time_ns",
                                  "rate", "price"})
                if (in.has(c))
                    copy(c, in.i64(c));
            if (in.has("volume"))
                copy("volume", in.f64("volume"));
            out.finish();
        }
        fs::remove_all(dir / name);
        fs::rename(dir / "cut" / name, dir / name);
    }
}

// 每次喂给策略的线。持仓比例不比：一边是强制平掉的，一边是下单平掉的，差几分钟。
struct Fed {
    std::int64_t now_ns{};
    std::vector<wasm::layout::BarInput> bars;
};
std::vector<Fed> fed(const fs::path& log) {
    std::vector<Fed> out;
    wasm::InputLogReader reader(log);
    while (reader.next()) {
        if (reader.is_boot())
            continue;
        wasm::layout::InputHeader head{};
        std::memcpy(&head, reader.input().data(), sizeof(head));
        Fed& f = out.emplace_back(Fed{head.now_ns, {}});
        f.bars.resize(head.n_bars);
        std::memcpy(f.bars.data(), reader.input().data() + sizeof(head),
                    head.n_bars * sizeof(wasm::layout::BarInput));
        for (auto& b : f.bars)
            b.position_weight = 0;
    }
    return out;
}

void expect_same_files(const fs::path& a, const fs::path& b) {
    std::size_t files = 0;
    for (const auto& f : fs::recursive_directory_iterator(a))
        if (f.is_regular_file()) {
            ++files;
            const auto name = fs::relative(f.path(), a);
            EXPECT_EQ(slurp(f.path()), slurp(b / name)) << name;
        }
    EXPECT_GT(files, 10u);
}

} // namespace

TEST(Members, AreReadAndChecked) {
    PairWorld w;
    const auto path = w.root / "refdata.json";
    const auto plain = slurp(path);
    EXPECT_EQ(load_refdata(path)[1].next_listed(7), 7); // 没写就是一直在

    put(path, with_members(plain, "[[10,60],[60,90],[120,null]]")); // 头尾相接的可以
    const auto eth = load_refdata(path)[1];
    for (const auto& [from, next] : {std::pair{0, 10},
                                     {10, 10},
                                     {59, 59},
                                     {60, 60},
                                     {89, 89},
                                     {90, 120},
                                     {119, 120},
                                     {120, 120},
                                     {1'000, 1'000}})
        EXPECT_EQ(eth.next_listed(from), next) << from;
    put(path, with_members(plain, "[[10,60]]"));
    EXPECT_EQ(load_refdata(path)[1].next_listed(60), INT64_MAX); // 走了就不再回来

    for (const char* bad : {"[]", "null", "{}", "7", "[10,60]", "[[10]]", "[[10,60,90]]",
                            "[[\"10\",60]]", "[[10.5,60]]", "[[null,60]]", "[[60,60]]", "[[60,10]]",
                            "[[10,60],[59,90]]", "[[60,90],[10,20]]", "[[10,null],[60,90]]"}) {
        put(path, with_members(plain, bad));
        try {
            load_refdata(path);
            ADD_FAILURE() << bad << " 没有被拒绝";
        } catch (const std::invalid_argument& e) {
            EXPECT_NE(std::string(e.what()).find("ETH：members"), std::string::npos) << e.what();
        }
    }
}

// 行情已经按名单切好的，refdata 里写不写成员段，结果一个字节都不能变：以前跑出来的成绩要还算数。
TEST(Members, ChangeNothingWhenTheDataIsAlreadyCut) {
    PairWorld w(true);
    const auto path = w.root / "refdata.json";
    const auto plain = slurp(path);
    const auto listed = with_members(
        plain, json_of({{at(kListed), at(kAway)}, {at(kAway + kAwayLen), at(kDelisted)}}));
    auto same = [&](std::int64_t from, std::int64_t to) {
        auto p = w.params();
        p.from_ns = from;
        p.to_ns = to;
        for (const auto& [out, text] : {std::pair{"plain", &plain}, {"listed", &listed}}) {
            put(path, *text);
            write(run(p), p, w.root / out);
        }
        expect_same_files(w.root / "plain", w.root / "listed");
    };
    same(0, INT64_MAX);
    same(0, at(kAway));     // 正好停在它离开的那一刻：一直拿到最后，不算离开
    same(0, at(kDelisted)); // 同上，下架
    same(at(kAway) - kMin, at(kAway) + 24 * kHour);
    same(at(kAway), at(kAway + kAwayLen)); // 整段都不在

    // 成员固定的策略不看名单
    PairWorld fixed;
    const auto old = run(fixed.params());
    put(fixed.root / "refdata.json", with_members(slurp(fixed.root / "refdata.json"), "[[0,1]]"));
    EXPECT_EQ(run(fixed.params()).equity, old.equity);
}

// 行情一直都有的（交易进程收到的就是这样），段外的不给策略看，离开的那一刻给一个 0。策略看到的、
// 生效的目标，和用切好的行情跑的逐位相同。
TEST(Members, MakeUncutDataLookLikeCutData) {
    PairWorld w;
    const std::vector<Member> members = {{at(kListed + 1440), at(kAway)},
                                         {at(kAway + kAwayLen), at(kDelisted - 1440)}};
    const auto wasm = flip_flop(true);
    put(w.root / "pair.wasm", {wasm.begin(), wasm.end()});
    const auto path = w.root / "refdata.json";
    const auto plain = slurp(path);

    put(path, with_members(plain, json_of(members)));
    auto p = w.params();
    p.input_log = w.root / "uncut.log";
    auto uncut = run(p);

    put(path, plain);
    cut(p.data / "binance_um/ETH", members);
    p.input_log = w.root / "cut.log";
    auto expected = run(p);

    // 同一刻的几个目标谁先谁后不算数：强制平仓的 0 记在策略那几个的前面，补的 0 在后面
    for (auto* r : {&uncut, &expected})
        std::ranges::sort(r->targets, {},
                          [](const auto& t) { return std::pair(t.ts_ns, t.instrument_id); });
    ASSERT_EQ(uncut.targets.size(), expected.targets.size());
    std::size_t zeros = 0;
    for (std::size_t k = 0; k < expected.targets.size(); ++k) {
        const auto &a = uncut.targets[k], &b = expected.targets[k];
        EXPECT_EQ(std::tuple(a.ts_ns, a.instrument_id, a.weight),
                  std::tuple(b.ts_ns, b.instrument_id, b.weight));
        zeros += b.instrument_id == 2 && b.weight == 0;
    }
    EXPECT_EQ(zeros, 2u);
    EXPECT_EQ(expected.close_outs, 2u);
    EXPECT_EQ(uncut.close_outs, 0u); // 有行情，自己下单平掉，不用强制平仓

    const auto a = fed(w.root / "uncut.log"), b = fed(w.root / "cut.log");
    ASSERT_EQ(a.size(), b.size());
    std::size_t without = 0;
    for (std::size_t k = 0; k < a.size(); ++k) {
        ASSERT_EQ(a[k].now_ns, b[k].now_ns);
        ASSERT_EQ(a[k].bars.size(), b[k].bars.size()) << (a[k].now_ns - kStart) / kMin;
        ASSERT_EQ(std::memcmp(a[k].bars.data(), b[k].bars.data(),
                              a[k].bars.size() * sizeof(wasm::layout::BarInput)),
                  0);
        without += a[k].bars.size() == 1;
    }
    EXPECT_GT(without, static_cast<std::size_t>(kAwayLen));

    std::int64_t position = 0;
    for (const auto& f : uncut.fills)
        if (f.instrument_id == 2) {
            position += f.side == Side::Buy ? f.qty : -f.qty;
            // 离开以后只剩平仓：一单挂出去没成交再吃单，几分钟的事
            const bool out = f.ts_ns > at(kAway) + kHour && f.ts_ns < at(kAway + kAwayLen);
            EXPECT_FALSE(out || f.ts_ns > at(kDelisted - 1440) + kHour);
        }
    EXPECT_EQ(position, 0);
}

// 门 5 只取最近几天的行情，早就离开名单的品种没有目录。这不是数据缺了；该有却没有的照样报错。
TEST(Members, ExcuseAMissingDirectoryOnlyWhenTheyWereAwayTheWholeTime) {
    PairWorld w(true);
    const auto path = w.root / "refdata.json";
    const auto plain = slurp(path);
    fs::remove_all(w.root / "col/binance_um/ETH");
    auto fails = [&](Params p) {
        try {
            run(p);
            ADD_FAILURE() << "没有报错";
        } catch (const wasm::StrategyError& e) {
            ADD_FAILURE() << "缺数据不是策略的错：" << e.what();
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("ETH"), std::string::npos) << e.what();
        }
    };
    auto p = w.params();
    p.from_ns = at(kAway);
    p.to_ns = at(kAway + kAwayLen);
    fails(p); // refdata 里没写成员段

    const auto listed =
        with_members(plain, json_of({{at(kListed), at(kAway)}, {at(kAway + kAwayLen), INT64_MAX}}));
    put(path, listed);
    const auto r = run(p);
    EXPECT_EQ(r.bars, static_cast<std::size_t>(kAwayLen));
    EXPECT_FALSE(r.fills.empty());
    for (const auto& t : r.targets)
        EXPECT_EQ(t.instrument_id, 1u);

    auto touching = p;
    touching.from_ns -= kMin; // 它在名单里的最后一分钟
    fails(touching);
    touching = p;
    touching.to_ns += kMin; // 它回来的第一分钟
    fails(touching);
    // 门 5 就是这样跑的：--from 写得很早，行情只有最近一段
    // 临时目录是同一个，w 从这里起不能再用
    PairWorld late(true);
    fs::remove_all(late.root / "col/binance_um/ETH");
    put(late.root / "refdata.json", listed);
    auto early = late.params();
    early.from_ns = 0;
    early.to_ns = p.to_ns;
    fails(early); // BTC 的行情从头就有，那时候 ETH 在名单里
    cut(late.root / "col/binance_um/BTCUSDT", {{p.from_ns, p.to_ns}});
    EXPECT_EQ(run(early).equity, r.equity);

    PairWorld fixed; // 成员固定的策略，缺了就是缺了
    put(fixed.root / "refdata.json", listed);
    fs::remove_all(fixed.root / "col/binance_um/ETH");
    auto q = fixed.params();
    q.from_ns = p.from_ns;
    q.to_ns = p.to_ns;
    fails(q);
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

// ---- 股票合约：分红和拆股 ----

namespace {

// 从第几分钟开始：第一次分红；拆股停盘、恢复；第二次分红，交易所漏结，头三分钟还没有成交
constexpr int kEx = 1440, kHalt = 2940, kResume = 3045, kMissed = 4320, kFirstTrade = kMissed + 3;

// 先造一条连续的价格（一直拿着、分红又买回来），再按分红和拆股倒推出成交价写进行情。
// 喂给策略的应该正好是原来那一条。
struct StockWorld {
    static constexpr int kMinutes = 4 * 1440;
    struct Table { // corp_actions.json 里写错一点会怎样
        int known = 2000, resume = kResume, shares = 4, through = kMinutes;
        std::string dividend = "2.00000000";
    };
    fs::path root = fs::temp_directory_path() / ("quant_stock_" + std::to_string(::getpid()));
    std::vector<double> o, h, l, c, v;
    std::vector<std::int64_t> traded; // 收盘的成交价

    StockWorld() {
        fs::remove_all(root);
        std::vector<std::int64_t> t, ro, rh, rl;
        std::vector<double> rv;
        std::mt19937_64 rng(20261226);
        double price = 100, scale = 1, shares = 1; // 成交价 = 连续的价格 × scale
        for (int i = 0; i < kMinutes; ++i) {
            const bool quiet = (i >= kHalt && i < kResume) || (i >= kMissed && i < kFirstTrade);
            const double open = price, before = scale, wick = quiet ? 0 : 0.05;
            const double last = i ? to_double(traded.back(), 4) : 0;
            price += quiet ? 0 : (static_cast<double>(rng() % 2001) - 1000) / 10'000;
            if (i == kEx)
                scale *= (last - 2) / last;
            if (i == kFirstTrade)
                scale *= (last - 0.25) / last;
            if (i == kResume) {
                scale /= 4;
                shares = 4;
            }
            o.push_back(open);
            c.push_back(price);
            h.push_back(std::max(open, price) + wick);
            l.push_back(std::min(open, price) - wick);
            v.push_back(quiet ? 0 : 1 + i % 7);
            auto raw = [](double x) { return static_cast<std::int64_t>(std::llround(x * 10'000)); };
            const double early = i == kEx ? before : scale; // 那一分钟里先跌的是收盘和最低
            t.push_back(at(i));
            ro.push_back(raw(o.back() * early));
            rh.push_back(raw(h.back() * early));
            rl.push_back(raw(l.back() * scale));
            traded.push_back(raw(c.back() * scale));
            rv.push_back(v.back() * shares);
        }
        DatasetWriter bars(root / "col/binance_um/EWYUSDT/bars");
        bars.add("open_time_ns", std::span<const std::int64_t>(t));
        bars.add("open", std::span<const std::int64_t>(ro));
        bars.add("high", std::span<const std::int64_t>(rh));
        bars.add("low", std::span<const std::int64_t>(rl));
        bars.add("close", std::span<const std::int64_t>(traded));
        bars.add("volume", std::span<const double>(rv));
        bars.finish();
        // 除息那一刻连着结两次：一次平常的资金费，一次分红，每份 1.90（表里写的是 2.00）
        const std::vector<std::int64_t> ft{at(0), at(kEx), at(kEx), at(4800)},
            fr{10'000, 7'000, -1'900'000, 9'000}, fp{1'000'000, 1'000'000, 1'000'000, 250'000},
            special{0, 0, 1, 0};
        DatasetWriter funding(root / "col/binance_um/EWYUSDT/funding");
        funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
        funding.add("rate", std::span<const std::int64_t>(fr));
        funding.add("price", std::span<const std::int64_t>(fp));
        funding.add("special", std::span<const std::int64_t>(special));
        funding.finish();
        put(root / "refdata.json", R"({"instruments":[{"id":1,"venue":"binance_um","kind":"perp",
            "symbol":"EWYUSDT","market":"EQUITY","price_exp":4,"qty_exp":2,"tick":"0.0001","lot":"0.01",
            "min_notional":"5","maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0.0002"}]})");
        table({});
    }
    ~StockWorld() { fs::remove_all(root); }

    void table(const Table& x) const {
        auto action = [](const char* kind, int limit, int effective, int resume,
                         const std::string& versions) {
            return R"({"venue":"binance_um","symbol":"EWYUSDT","ex_date":"2026-01-02","kind":")" +
                   std::string(kind) + R"(","reduce_only_ns":)" +
                   (limit ? std::to_string(at(limit)) : "null") + R"(,"effective_ns":)" +
                   std::to_string(at(effective)) + R"(,"resume_ns":)" + std::to_string(at(resume)) +
                   R"(,"versions":[)" + versions + "]}";
        };
        auto known = [](int minute, const std::string& what) {
            return R"({"known_ns":)" + std::to_string(at(minute)) + "," + what + "}";
        };
        put(root / "corp_actions.json",
            R"({"through_ns":)" + std::to_string(at(x.through)) + R"(,"actions":[)" +
                action("cash_dividend", kEx - 30, kEx, kEx + 1,
                       known(600, R"("amount":"1.5")") + "," +
                           known(1000, R"("amount":")" + x.dividend + "\"")) +
                "," +
                action("split", 0, kHalt, x.resume,
                       known(x.known, R"("shares_new":)" + std::to_string(x.shares) +
                                          R"(,"shares_old":1)")) +
                "," +
                action("cash_dividend", 0, kMissed, kMissed + 1,
                       known(kMissed, R"("amount":"0.25")")) +
                "]}");
    }

    // 策略只在第 first、second 分钟收盘时开口，其余时候不说话，也就是沿用上次的目标。
    Params says(int first, double weight, int second = -1, double then = 0) const {
        char wat[2048];
        std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
          (data (i32.const 0) "\03\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
          (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00")
          (func (export "qs_spec") (result i32) i32.const 0)
          (func (export "qs_input") (param i32) (result i32) i32.const 128)
          (func (export "qs_panic_buf") (result i32) i32.const 64)
          (func (export "qs_on_bar") (param i32) (result i32) (local $again i32)
            (local.set $again (i64.eq (i64.load (i32.const 128)) (i64.const %lld)))
            (f64.store (i32.const 528)
              (select (f64.const %.17g) (f64.const %.17g) (local.get $again)))
            (select (i32.const 512) (i32.const 900)
              (i32.or (local.get $again) (i64.eq (i64.load (i32.const 128)) (i64.const %lld)))))))",
                      static_cast<long long>(at(second)), then, weight,
                      static_cast<long long>(at(first)));
        const auto wasm = wasmtime::wat2wasm(wat).unwrap();
        put(root / "says.wasm", {wasm.begin(), wasm.end()});
        Params p;
        p.strategy = root / "says.wasm";
        p.data = root / "col";
        p.refdata = root / "refdata.json";
        return p;
    }
};

std::int64_t signed_qty(const Fill& f) {
    return f.side == Side::Buy ? f.qty : -f.qty;
}
std::vector<std::pair<std::int64_t, double>> changes(const Result& r) {
    std::vector<std::pair<std::int64_t, double>> out;
    for (const auto& t : r.targets)
        out.emplace_back((t.ts_ns - kStart) / kMin, t.weight);
    return out;
}
using Changes = std::vector<std::pair<std::int64_t, double>>;

} // namespace

TEST(Stock, TheStrategySeesOneContinuousSeries) {
    StockWorld w;
    auto p = w.says(1, 0.5);
    p.input_log = w.root / "input.log";
    run(p);
    const auto seen = fed(p.input_log);
    ASSERT_EQ(seen.size(), w.c.size());
    for (std::size_t i = 0; i < seen.size(); ++i) {
        const auto& b = seen[i].bars.at(0);
        for (const auto& [got, want] :
             {std::pair{b.open, w.o[i]}, {b.high, w.h[i]}, {b.low, w.l[i]}, {b.close, w.c[i]}})
            ASSERT_NEAR(got / want, 1, 1e-5) << i;
        EXPECT_EQ(b.volume, w.v[i]) << i;

        // 下一件：公布了、还没生效的才看得到。第二次分红到除息那一刻才知道，一直看不到
        const int now = static_cast<int>(i) + 1;
        const bool dividend = now >= 600 && now < kEx, split = now >= 2000 && now < kHalt;
        EXPECT_EQ(b.flags, dividend ? wasm::layout::kActionDividend
                           : split  ? wasm::layout::kActionSplit
                                    : 0u)
            << i;
        EXPECT_EQ(b.action_ns, dividend ? at(kEx) : split ? at(kHalt) : 0) << i;
        const double amount = now < 1000 ? 1.5 : 2;
        EXPECT_EQ(b.action_ratio, dividend ? amount / to_double(w.traded[i], 4)
                                  : split  ? 4
                                           : 0)
            << i;
        // 分红是拿资金费结的，但它不是资金费率
        EXPECT_EQ(b.funding_rate, now < kEx ? 0.0001 : now < 4800 ? 0.00007 : 0.00009) << i;
    }
}

TEST(Stock, TheNextActionIsTheNearestOne) {
    StockWorld w;
    w.table({.known = 1200}); // 拆股早早公布：1200 到除息之间，两件都知道
    auto p = w.says(1, 0.5);
    p.input_log = w.root / "input.log";
    run(p);
    const auto seen = fed(p.input_log);
    EXPECT_EQ(seen.at(1300).bars.at(0).action_ns, at(kEx));
    EXPECT_EQ(seen.at(kEx + 1).bars.at(0).action_ns, at(kHalt));
}

// 从哪一分钟跑起，看到的涨跌都一样，差的只是一个固定的倍数。
TEST(Stock, ReturnsDoNotDependOnWhereTheRunStarts) {
    StockWorld w;
    for (int from : {kEx - 1, kEx, kEx + 1, kHalt + 10, kResume, kResume + 5, kMissed}) {
        auto p = w.says(1, 0.5);
        p.from_ns = at(from);
        p.input_log = w.root / ("from-" + std::to_string(from) + ".log");
        run(p);
        const auto seen = fed(p.input_log);
        ASSERT_EQ(seen.size(), w.c.size() - static_cast<std::size_t>(from));
        const double level = seen[0].bars[0].open / w.o[static_cast<std::size_t>(from)];
        for (std::size_t k = 0; k < seen.size(); ++k) {
            const auto& b = seen[k].bars[0];
            const std::size_t i = k + static_cast<std::size_t>(from);
            for (const auto& [got, want] :
                 {std::pair{b.open, w.o[i]}, {b.high, w.h[i]}, {b.low, w.l[i]}, {b.close, w.c[i]}})
                ASSERT_NEAR(got / want / level, 1, 1e-5) << "从 " << from << " 跑到 " << i;
        }
    }
}

TEST(Stock, IsFlatAroundASplitAndGetsTheDividendAsRealCash) {
    StockWorld w;
    const auto p = w.says(1, 0.5);
    const auto r = run(p);
    // 停盘前 2 小时清仓，恢复 1 小时后换回策略原来说的
    EXPECT_EQ(changes(r), (Changes{{1, 0.5}, {kHalt - 120, 0}, {kResume + 60, 0.5}}));

    std::int64_t position = 0, at_ex = 0;
    Money cash = r.initial;
    for (const auto& f : r.fills) {
        position += signed_qty(f);
        cash -= notional(f.price, 4, signed_qty(f), 2) + f.fee;
        if (f.ts_ns < at(kEx))
            at_ex = position;
        EXPECT_TRUE(f.ts_ns < at(kHalt - 60) || f.ts_ns >= at(kResume + 60)) << f.ts_ns;
        if (f.ts_ns < at(kHalt) && f.ts_ns >= at(kHalt - 120))
            EXPECT_EQ(f.side, Side::Sell);
    }
    EXPECT_GT(at_ex, 45'00);
    EXPECT_GT(position, 180'00); // 拆股以后同样的钱是四倍的股数
    // 整本账重算一遍：停盘时没有仓位，拆股前后的股数不会混在一起
    EXPECT_EQ(cash - r.funding + notional(w.traded.back(), 4, position, 2), r.final_equity);

    ASSERT_EQ(r.corp_actions.size(), 1u);
    const CorpCount& n = r.corp_actions.at("EWYUSDT");
    EXPECT_EQ(std::tuple(n.dividends, n.settled, n.splits, n.close_outs), std::tuple(2, 1, 1, 0));
    EXPECT_EQ(n.cash, notional(1'9000, 4, at_ex, 2)); // 按交易所结的 1.90，不是表里的 2.00
    // 一份跌了 2.00、拿回 1.90，同一分钟记账：权益没有假的尖刺。第二次交易所漏结，是真的亏
    for (int i = 1; i < StockWorld::kMinutes; ++i) {
        const Money step =
            r.equity[static_cast<std::size_t>(i)] - r.equity[static_cast<std::size_t>(i - 1)];
        if (i == kFirstTrade)
            EXPECT_NEAR(step, -notional(2500, 4, position, 2), r.initial / 400);
        else
            ASSERT_LT(std::abs(step), r.initial / 400) << i;
    }

    write(r, p, w.root / "out");
    const auto text = slurp(w.root / "out/result.json");
    EXPECT_NE(text.find("\"corp_actions\""), std::string::npos);
    EXPECT_NE(text.find("\"settled\": 1"), std::string::npos);
}

TEST(Stock, WhatTheStrategySaysDuringTheSplitCountsAfterwards) {
    StockWorld w;
    EXPECT_EQ(changes(run(w.says(1, 0.5, kHalt + 30, -0.25))),
              (Changes{{1, 0.5}, {kHalt - 120, 0}, {kResume + 60, -0.25}}));
    // 出来的那一分钟正好又开口，听新的
    EXPECT_EQ(changes(run(w.says(1, 0.5, kResume + 60, -0.25))),
              (Changes{{1, 0.5}, {kHalt - 120, 0}, {kResume + 60, -0.25}}));
    // 从来没说过话的，出来时也不替它编一个
    EXPECT_EQ(changes(run(w.says(kResume + 90, 0.5))),
              (Changes{{kHalt - 120, 0}, {kResume + 90, 0.5}}));
}

// 停盘的那一刻才公布，来不及平：按停盘前的价格强制平掉，不拿旧股数去算新价格。
TEST(Stock, WhatIsLeftAtTheHaltIsClosedOut) {
    StockWorld w;
    w.table({.known = kHalt});
    const auto r = run(w.says(1, 0.5));
    EXPECT_EQ(changes(r), (Changes{{1, 0.5}, {kHalt, 0}, {kResume + 60, 0.5}}));
    EXPECT_EQ(r.corp_actions.at("EWYUSDT").close_outs, 1u);
    std::int64_t position = 0;
    for (const auto& f : r.fills) {
        position += signed_qty(f);
        if (f.ts_ns != at(kHalt))
            continue;
        EXPECT_EQ(position, 0);
        EXPECT_FALSE(f.is_maker);
        EXPECT_LT(f.price, w.traded[kHalt - 1]);
        EXPECT_NEAR(to_double(f.price, 4) / to_double(w.traded[kHalt - 1], 4), 1, 0.0003);
    }
    // 拿着旧股数去算新价格的话，恢复那一分钟会少掉四分之三
    for (std::size_t i = kHalt; i < kFirstTrade; ++i)
        ASSERT_LT(std::abs(r.equity[i] - r.equity[i - 1]), r.initial / 400) << i;
}

TEST(Stock, AddsNothingWhileTheVenueOnlyTakesReduceOnlyOrders) {
    StockWorld w;
    const auto r = run(w.says(kEx - 20, 0.5)); // 除息前 30 分钟起只收减仓的单
    ASSERT_FALSE(r.fills.empty());
    EXPECT_GE(r.fills[0].ts_ns, at(kEx + 1));
    EXPECT_LT(r.fills[0].ts_ns, at(kEx + 20)); // 放开以后自己接着做，不用策略再说一遍
    EXPECT_EQ(r.risk_rejects + r.venue_rejects, 0u);
    EXPECT_EQ(r.corp_actions.at("EWYUSDT").cash, 0);
}

// 除息那一刻才平仓的：分红已经结给它（做空的已经付了），就不能再按除息前的价格成交。
TEST(Stock, TheDividendIsNotAFreeLunch) {
    StockWorld w;
    for (const auto algo : {oms::Algo::PassiveThenCross, oms::Algo::Immediate})
        for (const double weight : {0.5, -0.5}) {
            auto p = w.says(1, weight, kEx, 0);
            p.algo = algo;
            const auto r = run(p);
            const auto exit = std::ranges::find_if(
                r.fills, [&](const Fill& f) { return signed_qty(f) * weight < 0; });
            ASSERT_NE(exit, r.fills.end());
            EXPECT_GE(exit->ts_ns, at(kEx + 1));
            EXPECT_NEAR(to_double(exit->price, 4) / to_double(w.traded[kEx], 4), 1, 0.005);
            EXPECT_EQ(r.corp_actions.at("EWYUSDT").settled, 1u);
            for (std::size_t i = kEx - 5; i < kEx + 5; ++i)
                ASSERT_LT(std::abs(r.equity[i] - r.equity[i - 1]), r.initial / 400) << i;
        }
}

TEST(Stock, RefusesToGuessWhatTheTableDoesNotSay) {
    StockWorld w;
    auto p = w.says(1, 0.5);
    auto why = [&](const Params& x) -> std::string {
        try {
            run(x);
        } catch (const wasm::StrategyError& e) {
            ADD_FAILURE() << "表的问题不是策略的错：" << e.what();
        } catch (const std::runtime_error& e) {
            return e.what();
        }
        return "";
    };
    w.table({.through = StockWorld::kMinutes - 1});
    EXPECT_NE(why(p).find("EWYUSDT：分红和拆股只查到 2026-01-04，行情到 2026-01-05"),
              std::string::npos)
        << why(p);
    auto shorter = p;
    shorter.to_ns = at(StockWorld::kMinutes - 1);
    EXPECT_EQ(why(shorter), "");

    w.table({.resume = kResume + 60}); // 恢复写晚了一小时：那一小时里价格已经是新的
    EXPECT_NE(why(p).find("恢复时刻"), std::string::npos) << why(p);
    w.table({.shares = 2});
    EXPECT_NE(why(p).find("恢复时刻"), std::string::npos) << why(p);
    w.table({.dividend = "200"});
    EXPECT_NE(why(p).find("比价格还高"), std::string::npos) << why(p);
    put(w.root / "corp_actions.json", R"({"actions":[]})"); // 旧格式
    EXPECT_NE(why(p).find("corp_actions.json"), std::string::npos) << why(p);
    fs::remove(w.root / "corp_actions.json");
    EXPECT_NE(why(p).find("没有 corp_actions.json"), std::string::npos) << why(p);
}

// 中间断了两天，价格真的可能差很多；隔得不久就只能是表错了。
TEST(Stock, AfterALongGapThePriceMayReallyHaveMoved) {
    StockWorld w;
    const auto text = slurp(w.says(1, 0.5).strategy);
    const std::vector<std::uint8_t> wasm(text.begin(), text.end());
    const auto refdata = load_refdata(w.root / "refdata.json");
    for (int gap : {60, 2 * 1440}) {
        StrategyHost host(wasm, refdata);
        auto bar = [&](int minute, std::int64_t price) {
            host.begin(at(minute));
            host.add(0, {price, price, price, price, 1.0, 0, 0});
        };
        bar(kHalt - 1, 100'0000);
        if (gap < 1440)
            EXPECT_THROW(bar(kResume + gap, 40'0000), std::runtime_error);
        else
            EXPECT_NO_THROW(bar(kResume + gap, 40'0000));
    }

    // 断开的那段里先分红 2.00、再一拆四、再分红 0.25：100 → 98 → 24.5 → 24.25，一分没涨
    {
        wasm::InputLogWriter log(w.root / "gap.log", 0, wasm);
        StrategyHost host(wasm, refdata);
        host.set_input_log(&log);
        for (const auto& [minute, price] :
             {std::pair{kEx - 1, 100'0000}, {kFirstTrade + 60, 24'2500}}) {
            host.begin(at(minute));
            host.add(0, {price, price, price, price, 1.0, 0, 0});
            host.run(at(minute + 1), false, [](std::uint32_t) { return true; }, false);
        }
    }
    const auto seen = fed(w.root / "gap.log");
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_NEAR(seen[1].bars[0].close, seen[0].bars[0].close, 1e-9);
}

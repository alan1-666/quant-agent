// 端到端：假网关、真的 .wasm、模拟账户，整个进程的线程都在跑。

#include "world.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <sys/wait.h>

#include "check.hpp"
#include "engine.hpp"
#include "quant/core/colfile.hpp"
#include "replay.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::trader;
using namespace quant::trader::test;

namespace {

using Leg = std::tuple<std::int64_t, std::uint32_t, std::uint64_t>; // 收盘时刻、品种、权重的位模式

// 核心日志里收到的目标，和离线重放策略输入日志得到的目标，逐位一致。
void expect_same_targets(const World& w, const std::vector<std::uint8_t>& wasm,
                         std::uint32_t strategy = 3) {
    std::vector<Leg> live, replayed;
    for (const auto& log : w.core_logs())
        for (const auto& m : read_log(log))
            if (auto* t = std::get_if<TargetWeight>(&m); t && t->strategy_id == strategy)
                live.emplace_back(t->bar_close_ns, t->instrument_id,
                                  std::bit_cast<std::uint64_t>(t->weight));
    put(w.root / "replay.wasm", {wasm.begin(), wasm.end()});
    for (const auto& log : w.input_logs(strategy))
        for (const auto& t : backtest::replay(w.root / "replay.wasm", log).targets)
            replayed.emplace_back(t.ts_ns, t.instrument_id, std::bit_cast<std::uint64_t>(t.weight));
    EXPECT_FALSE(live.empty());
    EXPECT_EQ(live, replayed);
}

// 假网关的行情写成回测用的列文件：[first, end) 里开盘的线，只要 keep
// 的那些；没有线的那段也没有资金费。
void write_columns(
    const World& w, const Instrument& i, std::int64_t first, std::int64_t end,
    const std::function<bool(std::int64_t)>& keep = [](std::int64_t) { return true; }) {
    std::vector<std::int64_t> t, o, h, l, cl;
    std::vector<double> v;
    for (std::int64_t at = first; at < end; at += kMinuteNs) {
        if (!keep(at))
            continue;
        const Kline k = FakeGateway::bar(i, at);
        t.push_back(at);
        o.push_back(k.open);
        h.push_back(k.high);
        l.push_back(k.low);
        cl.push_back(k.close);
        v.push_back(to_double(k.volume, i.qty_exp));
    }
    DatasetWriter bars(w.root / "col/binance_um" / i.symbol / "bars");
    bars.add("open_time_ns", std::span<const std::int64_t>(t));
    bars.add("open", std::span<const std::int64_t>(o));
    bars.add("high", std::span<const std::int64_t>(h));
    bars.add("low", std::span<const std::int64_t>(l));
    bars.add("close", std::span<const std::int64_t>(cl));
    bars.add("volume", std::span<const double>(v));
    bars.finish();
    std::vector<std::int64_t> ft, fr, fp;
    for (std::int64_t at = first - first % FakeGateway::kFundingEvery; at <= end;
         at += FakeGateway::kFundingEvery)
        if (at >= first && keep(at - kMinuteNs)) {
            ft.push_back(at);
            fr.push_back(FakeGateway::rate(at));
            fp.push_back(FakeGateway::price(i, at));
        }
    DatasetWriter funding(w.root / "col/binance_um" / i.symbol / "funding");
    funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
    funding.add("rate", std::span<const std::int64_t>(fr));
    funding.add("price", std::span<const std::int64_t>(fp));
    funding.finish();
}

// body 跑着的时候，策略线程的心跳最久有几秒没动。看门狗看的就是它，5 秒是界线。
template <class F> double longest_silence(const World& w, F body) {
    std::atomic<bool> stop{false};
    auto watch = std::async(std::launch::async, [&] {
        double worst = 0;
        while (!stop) {
            worst =
                std::max(worst, metric(w.http("GET", "/metrics").body,
                                       "quant_trader_heartbeat_age_seconds{thread=\"strategy\"}"));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return worst;
    });
    try {
        body();
    } catch (const std::exception& e) {
        ADD_FAILURE() << e.what();
    }
    stop = true;
    return watch.get();
}

// 在另一个进程里跑 Child.<name>，等它结束，返回 waitpid 的状态。
int run_child(const std::string& name, const fs::path& dir) {
    int status = 0;
    const pid_t pid = start_child("Child." + name, dir);
    EXPECT_EQ(::waitpid(pid, &status, 0), pid);
    return status;
}

} // namespace

// 主链路：补历史、预热、恢复、下单、成交、结果文件，最后核心日志和策略输入日志都能重放。
// 设了 QUANT_TRADER_KEEP 就把现场留在那个目录里，tests/live/test_trader.py 拿它接着灌库、对齐。
TEST(EndToEnd, SeedStrategyWarmsUpTradesAndReplays) {
    const char* keep = std::getenv("QUANT_TRADER_KEEP");
    // 种子策略要 168 根小时线。从 11:50 开始，12:00 收盘的那根线给出第一个目标
    World w(kNoon - 10 * kMinuteNs, keep ? fs::path(keep) : fs::path());
    w.config["history_minutes"] = 169 * 60;
    const auto wasm = bytes_of(QUANT_SEED_WASM);
    w.strategy(3, 101, wasm);
    w.start();
    w.advance(30 * kSecondNs);
    EXPECT_EQ(w.account(101)["phase"], "waiting_target"); // 预热的输出不算数
    EXPECT_FALSE(w.holds(101));
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }, 15 * kMinuteNs));
    EXPECT_GE(*w.now, kNoon);
    EXPECT_LE(*w.now, kNoon + 3 * kMinuteNs); // 挂单两分钟没成交就吃单
    w.advance(5 * kMinuteNs);
    const json a = w.account(101);
    EXPECT_EQ(a["phase"], "active");
    EXPECT_EQ(a["state"], "active");
    EXPECT_TRUE(w.fake->received().empty()); // 一条命令都没有到真网关
    const std::string page = w.http("GET", "/metrics").body;
    for (const std::string stage : {"frame_to_core_done", "core_to_gateway",
                                    "exec_frame_to_gateway", "bar_frame_to_gateway"}) {
        EXPECT_GT(metric(page, "quant_trader_latency_seconds_count{stage=\"" + stage + "\"}"), 0)
            << stage;
        EXPECT_GT(metric(page, "quant_trader_latency_seconds_sum{stage=\"" + stage + "\"}"), 0)
            << stage;
    }
    w.stop();

    const auto fills = w.results("fill");
    ASSERT_FALSE(fills.empty());
    EXPECT_EQ(fills[0]["seq"], 1);
    EXPECT_EQ(fills[0]["mode"], "paper");
    std::int64_t held = 0;
    for (const auto& f : fills)
        held += f["side"].get<std::int64_t>() * f["qty"].get<std::int64_t>();
    EXPECT_EQ(w.saved_paper(101)["positions"][0]["position"], held);
    EXPECT_GT(w.results("equity").size(), 10u); // 每分钟一条
    EXPECT_TRUE(w.events("strategy_trapped").empty());
    EXPECT_EQ(w.events("strategy_loaded").size(), 1u);
    EXPECT_GT(w.check_replays(), 0u);
    expect_same_targets(w, wasm);

    // 策略看得到自己的实际持仓
    EXPECT_EQ(w.calls().at(0).bars.at(0).position_weight, 0.0);
    double target = 0;
    for (const auto& m : read_log(w.core_logs().at(0)))
        if (auto* t = std::get_if<TargetWeight>(&m))
            target = t->weight;
    ASSERT_NE(target, 0.0);
    EXPECT_NEAR(w.calls().back().bars.at(0).position_weight, target, 0.02);

    // 录下来的行情和原始帧。12 点前后各一个文件
    for (const char* hour : {"11", "12"}) {
        const std::string tail =
            "-20260301T" + std::string(hour) + "-" + build_hash().substr(0, 8) + ".rec";
        std::set<std::size_t> kinds;
        for (const auto& m : read_log(w.root / "record/binance_um" / ("market" + tail)))
            kinds.insert(m.index());
        for (const Msg& want : {Msg(Bbo{}), Msg(Kline{}), Msg(Funding{})})
            EXPECT_TRUE(kinds.contains(want.index())) << hour << " " << want.index();
        RecReader raw(w.root / "record/binance_um" / ("raw" + tail));
        const auto frame = raw.next_raw();
        ASSERT_TRUE(frame);
        EXPECT_TRUE(json::accept(std::string(frame->bytes.data(), frame->bytes.size())));
    }
}

// 同一段行情喂给模拟盘和回测。目标应当逐位一致；成交的时刻和价格规则不同，权益只要求很接近。
TEST(EndToEnd, PaperStaysCloseToTheBacktest) {
    const std::int64_t start = kNoon + 2 * kHourNs + 50 * kMinuteNs; // 中间跨过 16:00 的资金费
    World w(start);
    w.config["history_minutes"] = 170 * 60;
    // 结算结果比整点的线晚到。真交易所就是这样
    w.before_start = [](FakeGateway& g) { g.delay_settlement(12 * kSecondNs); };
    w.strategy(3, 101, bytes_of(QUANT_SEED_WASM));
    w.start();
    w.advance(4 * kHourNs);
    const std::int64_t end = *w.now;
    EXPECT_NE(w.account(101)["funding"], "0");
    w.stop();

    const Config c = w.load();
    const std::int64_t first = start - 170 * kHourNs;
    for (const auto& i : c.refdata)
        write_columns(w, i, first, end);
    backtest::Params p;
    p.strategy = QUANT_SEED_WASM;
    p.data = w.root / "col";
    p.refdata = w.root / "refdata.json";
    p.capital = 10'000 * kMoneyOne;
    p.input_log = w.root / "back.log";
    const auto back = backtest::run(p);

    // 策略看到的输入，除了持仓比例，每个字段都和回测一样。启动之前结算过的费率由网关补，所以预热时
    // 看到的也要一样
    std::map<std::int64_t, World::Call> theirs;
    for (auto& c : World::calls_in(p.input_log))
        theirs[c.head.now_ns] = std::move(c);
    std::set<double> rates;
    for (const auto& c : w.calls()) {
        const auto& b = theirs.at(c.head.now_ns);
        ASSERT_EQ(c.bars.size(), b.bars.size());
        for (std::size_t k = 0; k < c.bars.size(); ++k) {
            const auto &x = c.bars[k], &y = b.bars[k];
            EXPECT_EQ(
                std::tie(x.instrument_id, x.open_time_ns, x.open, x.high, x.low, x.close, x.volume),
                std::tie(y.instrument_id, y.open_time_ns, y.open, y.high, y.low, y.close,
                         y.volume));
            EXPECT_EQ(x.funding_rate, y.funding_rate) << (c.head.now_ns - start) / kMinuteNs;
            rates.insert(x.funding_rate);
        }
    }
    EXPECT_EQ(rates.size(), 8u); // 假网关一共七种费率，加上第一次结算之前的 0
    EXPECT_TRUE(w.events("funding_late").empty());

    std::map<std::int64_t, double> expected; // 回测只记变化
    for (const auto& t : back.targets)
        expected[t.ts_ns] = t.weight;
    std::size_t compared = 0;
    for (const auto& m : read_log(w.core_logs().at(0)))
        if (auto* t = std::get_if<TargetWeight>(&m)) {
            auto at = expected.upper_bound(t->bar_close_ns);
            ASSERT_NE(at, expected.begin());
            EXPECT_EQ(std::prev(at)->second, t->weight);
            ++compared;
        }
    EXPECT_EQ(compared, 4u); // 四个整点

    // 收益的差：从两边都到位（15:05）到最后。
    const std::int64_t from = start + 15 * kMinuteNs, to = end - kMinuteNs;
    std::map<std::int64_t, Money> live;
    for (const auto& e : w.results("equity"))
        live[e["ts_ns"]] = e["equity"];
    ASSERT_TRUE(live.contains(from) && live.contains(to));
    auto at = [&](std::int64_t t) {
        const auto i = std::ranges::lower_bound(back.times_ns, t) - back.times_ns.begin();
        return back.equity.at(static_cast<std::size_t>(i));
    };
    const Money paper = live[to] - live[from], sim = at(to) - at(from);
    EXPECT_NE(sim, 0);
    EXPECT_NEAR(static_cast<double>(paper), static_cast<double>(sim), 5.0 * kMoneyOne)
        << "资金一万，差超过 5 美元（5 个基点）";
}

// ---- 被杀掉再起来 ----

namespace {
void configure_restart(World& w) {
    w.config["history_minutes"] = 30;
    w.strategy(3, 101, constant_strategy(0.5));
}
} // namespace

// 只由下面那个测试在另一个进程里跑。
TEST(Child, HoldsAPositionAndDies) {
    const char* dir = std::getenv("QUANT_TRADER_CHILD_DIR");
    if (!dir)
        GTEST_SKIP() << "只在 KilledProcessPicksUpWhereItLeft 里用";
    World w(kNoon, dir);
    configure_restart(w);
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    ASSERT_EQ(w.cmd("reduce-only", "strategy:3").status, 200u);
    ASSERT_TRUE(w.advance_until([&] {
        const auto saved = w.root / "state/state.json";
        return !json::parse(read_all(saved.string()))["circuits"].empty();
    }));
    put(w.root / "died_at", std::to_string(w.now->load()));
    ::kill(::getpid(), SIGKILL);
}

TEST(EndToEnd, KilledProcessPicksUpWhereItLeft) {
    const fs::path dir = child_dir("kill");
    const int status = run_child("HoldsAPositionAndDies", dir);
    ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << "子进程没有按预期被杀";

    World w(std::stoll(read_all((dir / "died_at").string())) + 20 * kSecondNs, dir);
    w.keep = false;
    configure_restart(w);
    const json before = w.saved_paper(101);
    ASSERT_FALSE(before["positions"].empty());
    w.start();
    w.advance(30 * kSecondNs);
    EXPECT_EQ(w.saved_paper(101), before); // 钱和持仓接着用，没有多出一笔成交
    EXPECT_EQ(std::stod(w.position(101)),
              to_double(before["positions"][0]["position"].get<std::int64_t>(), 3));
    w.advance(3 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "reduce_only"); // 熔断没有因为重启就放开
    EXPECT_EQ(w.account(101)["phase"], "active");
    ASSERT_EQ(w.cmd("resume", "strategy:3").status, 200u);
    w.advance(kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_EQ(w.account(101)["disabled"], false);
    w.stop();

    // 两次启动的日志都能重放。被杀的那次，输出最多少一个结尾。策略的输入日志也是一次启动一份：
    // 一直往一份里写的话，重启次数多了，打开时光是从头核对就要超过看门狗的时限
    ASSERT_EQ(w.core_logs().size(), 2u);
    ASSERT_EQ(w.input_logs().size(), 2u);
    w.check_replays();
    expect_same_targets(w, constant_strategy(0.5));
    // 同一个权益、同一笔成交不会因为重启出现两次
    std::set<std::pair<json, json>> keys;
    for (const auto& f : w.results("fill"))
        EXPECT_TRUE(keys.emplace(f["boot"], f["seq"]).second);
    std::set<json> ids;
    for (const auto& f : w.results("fill"))
        EXPECT_TRUE(ids.insert(f["cl_id"]).second); // 订单号跨重启不重复
}

// 时钟往回跳了十分钟：停在原地等它追上来，这段时间没人管仓位。所以退出，让 systemd 拉起来。
TEST(Child, ClockJumpsBack) {
    const char* dir = std::getenv("QUANT_TRADER_CHILD_DIR");
    if (!dir)
        GTEST_SKIP() << "只在 ClockJumpingBackEndsTheProcess 里用";
    World w(kNoon, dir);
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    w.advance(kMinuteNs);
    *w.now -= 3 * kSecondNs; // 校时差几秒，忍过去
    w.advance(10 * kSecondNs);
    put(w.root / "small_step_ok", "1");
    *w.now -= 10 * kMinuteNs;
    std::this_thread::sleep_for(std::chrono::seconds(30)); // 早该退出了
}

TEST(EndToEnd, ClockJumpingBackEndsTheProcess) {
    const fs::path dir = child_dir("clock");
    const int status = run_child("ClockJumpsBack", dir);
    EXPECT_TRUE(fs::exists(dir / "small_step_ok"));
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 3) << status;
    fs::remove_all(dir);
}

// 峰值和当日起点要存下来，重启后接着用：不然每重启一次，回撤就从头算起。
TEST(EndToEnd, EquityMarksSurviveARestart) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.stop();
    const fs::path file = w.root / "state/state.json";
    json saved = json::parse(read_all(file.string()));
    json& marks = saved["accounts"].is_array() ? saved["accounts"][0]["marks"]
                                               : saved["accounts"]["101"]["marks"];
    EXPECT_GE(marks["peak"].get<Money>(), 10'000 * kMoneyOne);
    EXPECT_GT(marks["day_start"].get<Money>(), 0);
    marks["peak"] = 10'500 * kMoneyOne;
    put(file, saved.dump());
    w.start();
    w.advance(kMinuteNs);
    EXPECT_EQ(std::stod(w.account(101)["peak"].get<std::string>()), 10'500);
    w.stop();
}

// 回撤停机以后人工恢复：峰值从那时的权益重新算，而且要存下来，不然下一次重启又锁上。
TEST(EndToEnd, ResumingADrawdownSurvivesARestart) {
    World w;
    w.strategy(3, 101, constant_strategy(0)); // 空仓，权益一直是 10000
    w.start();
    w.advance(2 * kMinuteNs);
    w.stop();
    const fs::path file = w.root / "state/state.json";
    json saved = json::parse(read_all(file.string()));
    saved["accounts"]["101"]["marks"]["peak"] = 12'000 * kMoneyOne;
    put(file, saved.dump());
    w.start();
    // 看策略那一级：账户刚起来时也是停机，那是在等恢复，不是回撤
    ASSERT_TRUE(w.advance_until([&] {
        const json all = w.state();
        return std::ranges::any_of(all["circuits"], [](const json& c) {
            return c["scope"] == "strategy:3" && c["reason"] == "drawdown";
        });
    }));
    w.cmd("resume", "strategy:3");
    ASSERT_TRUE(w.advance_until([&] { return w.account(101)["state"] == "active"; }));
    for (int boot = 0; boot < 2; ++boot) {
        w.advance(kMinuteNs);
        EXPECT_EQ(w.account(101)["state"], "active") << boot;
        EXPECT_EQ(std::stod(w.account(101)["peak"].get<std::string>()), 10'000) << boot;
        w.stop();
        if (boot == 0)
            w.start();
    }
    w.check_replays();
}

// 正常退出要撤掉挂单。用实盘账户加假网关：它收了单从不成交，挂单一定还在。
TEST(EndToEnd, ShutdownCancelsRestingOrders) {
    World w;
    w.go_live();
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + kDay);
    w.start();
    auto last_new = [&] {
        const auto got = w.fake->received();
        return std::ranges::find(got.rbegin(), got.rend(), GatewayCmd::Kind::New,
                                 &GatewayCmd::kind) -
               got.rbegin();
    };
    ASSERT_TRUE(w.advance_until(
        [&] { return last_new() < static_cast<std::ptrdiff_t>(w.fake->received().size()); }));
    w.trader->stop();
    const auto got = w.fake->received();
    ASSERT_FALSE(got.empty());
    EXPECT_EQ(got.back().kind, GatewayCmd::Kind::CancelAll);
    EXPECT_EQ(got.back().account_id, 101u);
    EXPECT_EQ(w.fake->open_orders(), 0u);
    w.stop();
}

// 停着的时候跨过了一次结算。模拟账户补不回这笔钱（不知道费率），但要说出来。
TEST(EndToEnd, ASettlementMissedWhileStoppedIsReported) {
    World w(kNoon + 4 * kHourNs - 10 * kMinuteNs);
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    w.advance(kNoon + 4 * kHourNs - 30 * kSecondNs - *w.now);
    ASSERT_TRUE(w.holds(101));
    w.stop();
    *w.now += kMinuteNs;
    w.start();
    w.advance(11 * kMinuteNs);
    w.stop();
    const auto told = w.events("funding_missed");
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0]["scope"], "account:101");
    EXPECT_EQ(told[0]["detail"]["due_ns"], kNoon + 4 * kHourNs);
    EXPECT_EQ(w.saved_paper(101)["funding"], 0);
}

// 重启以后，启动之前的费率要补回来。只看得到下一次结算的话，在那之前策略看到的都是 0，
// 看费率定仓位的策略会把仓位平掉，行情没变就白付一来一回。补的是历史，不能再扣一次钱。
TEST(EndToEnd, ARestartShowsTheStrategyTheSameFundingRates) {
    World w(kNoon + kHourNs);
    w.config["history_minutes"] = 10 * 60; // 里面有 8:00 的那一次
    const double scale = 2'000;            // 万分之一的费率，目标是两成仓
    w.strategy(3, 101, funding_strategy(scale));
    json before;
    for (int boot = 0; boot < 2; ++boot) {
        w.start();
        ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
        w.advance(3 * kMinuteNs);
        w.stop();
        if (boot == 0)
            before = w.saved_paper(101);
    }
    EXPECT_EQ(w.saved_paper(101), before); // 没有多一笔成交，也没有多扣一次资金费
    EXPECT_EQ(before["funding"], 0);

    const double rate = to_double(FakeGateway::rate(kNoon - 4 * kHourNs), kMoneyExp);
    std::size_t targets = 0;
    ASSERT_EQ(w.core_logs().size(), 2u);
    for (const auto& log : w.core_logs())
        for (const auto& m : read_log(log))
            if (auto* t = std::get_if<TargetWeight>(&m)) {
                EXPECT_EQ(t->weight, rate * scale) << log;
                ++targets;
            } else if (auto* f = std::get_if<Funding>(&m)) {
                EXPECT_EQ(f->settled, 0u); // 补的历史不进核心线程
            }
    EXPECT_GE(targets, 6u);
}

// 停机期间策略被下线了：重启后没人声明要这个账户，但它还有持仓，必须有人去平。
TEST(EndToEnd, PositionLeftBehindByAMissingStrategyIsClosed) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.stop();
    EXPECT_FALSE(w.saved_paper(101)["positions"].empty()); // 正常退出不平仓
    w.remove_strategy(3);
    // 而且另一个策略已经在等这个账户了
    w.strategy(4, 101, constant_strategy(-0.25));
    w.start();
    ASSERT_TRUE(w.advance_until([&] {
        const json a = w.account(101);
        return !a.is_null() && a["strategy_id"] == 4 && w.holds(101);
    }));
    EXPECT_LT(std::stod(w.position(101)), 0);
    w.stop();
    EXPECT_EQ(w.events("strategy_unloaded").size(), 1u);
    w.check_replays();
}

// 零头小于最小名义价值，平不掉。下一个策略不交易这个品种，也不能因此一启动就停机；重启后仍然认得。
TEST(EndToEnd, LeftoversDoNotLockTheNextStrategy) {
    World w;
    w.strategy(3, 101, constant_strategy(0.01)); // 一百美元
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.stop();
    const json held = w.saved_paper(101)["positions"];
    // 交易所把最小名义价值提到了五百美元
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    for (auto& i : ref["instruments"])
        i["min_notional"] = "500";
    put(w.root / "refdata.json", ref.dump());
    w.remove_strategy(3);
    w.strategy(4, 101, constant_strategy(0.5, 2), {2});
    w.start();
    for (int boot = 0; boot < 2; ++boot) {
        ASSERT_TRUE(w.advance_until([&] {
            const std::string p = w.position(101, 2);
            return !p.empty() && std::stod(p) > 0;
        })) << boot;
        w.advance(kMinuteNs);
        EXPECT_EQ(w.account(101)["state"], "active");
        w.stop();
        EXPECT_EQ(w.saved_paper(101)["positions"][0], held[0]); // 零头原样留着
        w.start();
    }
    w.stop();
    const auto told = w.events("leftover_position");
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0]["detail"]["instrument_id"], 1);
}

// ---- 断线 ----

TEST(EndToEnd, OutageStopsOrdersAndMissesNoBar) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.fake->set_down(true);
    w.advance(5 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "unavailable");
    w.fake->set_down(false);
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active"); // 断线自己来自己走，不用人恢复
    w.stop();
    w.check_replays();
    expect_same_targets(w, constant_strategy(0.5));

    // 断着的时候一条命令都没有发
    bool down = false;
    std::int64_t from = 0, to = 0;
    for (const auto& m : read_log(w.core_logs().at(0)))
        if (auto* s = std::get_if<MdStatus>(&m)) {
            const bool now_down = s->state == MdStatus::State::Unavailable;
            if (now_down && !down)
                from = s->recv_ts;
            if (!now_down && down)
                to = s->recv_ts;
            down = now_down;
        }
    ASSERT_GT(to, from);
    std::istringstream out(read_all(fs::path(w.core_logs().at(0)).replace_extension(".out")));
    for (std::string line; std::getline(out, line);) {
        long long t = 0;
        if (std::sscanf(line.c_str(), "cmd t=%lld", &t) == 1)
            EXPECT_FALSE(t > from && t < to) << line;
    }
    // 策略看到的每一分钟首尾相接
    const auto calls = w.calls();
    for (std::size_t k = 1; k < calls.size(); ++k)
        EXPECT_EQ(calls[k].head.now_ns, calls[k - 1].head.now_ns + kMinuteNs);
    EXPECT_GT(calls.back().head.now_ns, to);
}

// 离场的那一句正好落在断线期间，之后策略再也不开口。补线以后要照它最后说的办。
TEST(EndToEnd, AnExitSignalDuringAnOutageIsStillCarriedOut) {
    World w;
    const auto wasm = exit_once_strategy(0.5, kNoon + 6 * kMinuteNs);
    w.strategy(3, 101, wasm);
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }, 4 * kMinuteNs));
    w.advance(kNoon + 4 * kMinuteNs + 30 * kSecondNs - *w.now);
    w.fake->set_down(true);
    w.advance(5 * kMinuteNs);
    EXPECT_TRUE(w.holds(101));
    w.fake->set_down(false);
    w.advance(3 * kMinuteNs);
    EXPECT_FALSE(w.holds(101));
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_GT(metric(w.http("GET", "/metrics").body,
                     "quant_trader_late_targets_total{account=\"101\",strategy=\"3\"}"),
              0);
    w.stop();
    EXPECT_EQ(w.events("strategy_caught_up").size(), 1u);
    expect_same_targets(w, wasm);
    w.check_replays();
}

// 断线三天半：补的线比要留的历史长，给出的目标比队列能放的多。一根都不能丢，也不能把进程撑垮。
TEST(EndToEnd, ALongOutageIsCaughtUpMinuteByMinute) {
    World w;
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    std::vector<std::uint32_t> ids{1, 2};
    while (ids.size() < 10) {
        json more = ref["instruments"][0];
        ids.push_back(static_cast<std::uint32_t>(ids.size() + 1));
        more["id"] = ids.back();
        more["symbol"] = "X" + std::to_string(ids.back());
        ref["instruments"].push_back(more);
    }
    put(w.root / "refdata.json", ref.dump());
    w.config["venues"][0]["instruments"] = ids;
    const auto wasm = basket_strategy(10, 0.05);
    w.strategy(3, 101, wasm, ids);
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.fake->set_down(true);
    w.advance(kMinuteNs);
    w.step_ns = 84 * kHourNs;
    w.advance(84 * kHourNs);
    w.step_ns = 5 * kSecondNs;
    w.fake->set_down(false);
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    w.stop();
    const auto calls = w.calls();
    EXPECT_GT(calls.size(), 84u * 60);
    for (std::size_t k = 1; k < calls.size(); ++k)
        ASSERT_EQ(calls[k].head.now_ns, calls[k - 1].head.now_ns + kMinuteNs);
    expect_same_targets(w, wasm);
    w.check_replays();
}

// 恢复以后，两个品种的线补完的先后差了 15 秒。线一根不缺，就不能当成缺线。
TEST(EndToEnd, BackfillThatFinishesUnevenlyIsWaitedFor) {
    World w;
    w.before_start = [](FakeGateway& g) { g.delay_backfill(2, 15 * kSecondNs); };
    w.strategy(3, 101, pair_strategy(), {1, 2});
    w.start();
    w.advance(3 * kMinuteNs);
    w.fake->set_down(true);
    w.advance(5 * kMinuteNs);
    w.fake->set_down(false);
    w.advance(3 * kMinuteNs);
    w.stop();
    const auto calls = w.calls();
    EXPECT_GT(calls.size(), 60u);
    for (const auto& c : calls)
        EXPECT_EQ(c.head.n_bars, 2u) << (c.head.now_ns - kNoon) / kMinuteNs;
    EXPECT_TRUE(w.events("bar_too_late").empty());
    w.check_replays();
}

// 等过了头，线才来：没法重算，但不能一声不响。
TEST(EndToEnd, BarsThatComeAfterTheirMinuteWasRunAreReported) {
    World w;
    w.before_start = [](FakeGateway& g) { g.delay_backfill(2, 3 * kMinuteNs); };
    w.strategy(3, 101, pair_strategy(), {1, 2});
    w.start();
    w.advance(5 * kMinuteNs);
    w.stop();
    EXPECT_EQ(w.events("bar_too_late").size(), 1u);  // 晚了一片，只说一次
    EXPECT_EQ(w.events("short_history").size(), 0u); // 这个策略不要历史
}

// 结算结果一直不来：等一阵，说一声，用旧的费率接着跑，这一分钟的目标不能因此作废。
TEST(EndToEnd, ASettlementThatNeverComesDoesNotStopTheStrategy) {
    World w(kNoon + 4 * kHourNs - 3 * kMinuteNs);
    w.before_start = [](FakeGateway& g) { g.delay_settlement(kHourNs); };
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    w.advance(6 * kMinuteNs);
    EXPECT_EQ(metric(w.http("GET", "/metrics").body,
                     "quant_trader_late_targets_total{account=\"101\",strategy=\"3\"}"),
              0);
    w.stop();
    EXPECT_EQ(w.events("funding_late").size(), 1u);
    const auto calls = w.calls();
    for (std::size_t k = 1; k < calls.size(); ++k)
        ASSERT_EQ(calls[k].head.now_ns, calls[k - 1].head.now_ns + kMinuteNs);
}

// 一个品种缺一根线：等够时间后照常调用，只是输入里没有它；都缺就跳过这一分钟。和回测同一个约定。
TEST(EndToEnd, WaitsForLateBarsThenRunsWithoutTheMissingOne) {
    World w;
    const std::int64_t gap = kNoon + 3 * kMinuteNs, hole = kNoon + 5 * kMinuteNs;
    w.before_start = [&](FakeGateway& g) {
        g.drop_bar(2, gap);
        g.drop_bar(1, hole);
        g.drop_bar(2, hole);
    };
    w.strategy(3, 101, pair_strategy(), {1, 2});
    w.start();
    w.advance(8 * kMinuteNs);
    w.stop();
    std::map<std::int64_t, std::size_t> bars; // 收盘时刻 → 有几个品种
    for (const auto& c : w.calls())
        bars[c.head.now_ns] = c.head.n_bars;
    EXPECT_EQ(bars.at(gap), 2u);
    EXPECT_EQ(bars.at(gap + kMinuteNs), 1u);
    EXPECT_EQ(bars.at(gap + 2 * kMinuteNs), 2u);
    EXPECT_FALSE(bars.contains(hole + kMinuteNs));
    EXPECT_TRUE(bars.contains(hole + 2 * kMinuteNs));
    // 真的等过：缺线的那一分钟，目标晚了 bar_wait 才出来
    std::int64_t now = 0;
    for (const auto& m : read_log(w.core_logs().at(0)))
        if (auto* t = std::get_if<Tick>(&m))
            now = t->now_ns;
        else if (auto* t = std::get_if<TargetWeight>(&m); t && t->bar_close_ns == gap + kMinuteNs)
            EXPECT_GE(now, t->bar_close_ns + w.load().bar_wait_ns);
    expect_same_targets(w, pair_strategy());
    w.check_replays();
}

// ---- 策略出错 ----

TEST(EndToEnd, TrapStopsOnlyThatStrategyUntilAPersonResumesIt) {
    World w;
    const auto bad = constant_strategy(0.5, 1, kNoon + 5 * kMinuteNs);
    w.strategy(3, 101, bad);
    w.strategy(4, 102, constant_strategy(0.5, 2), {2});
    w.start();
    w.advance(8 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "reduce_only");
    EXPECT_TRUE(w.holds(101)); // 出错不等于要平仓
    EXPECT_EQ(w.account(102)["state"], "active");
    w.stop();
    ASSERT_EQ(w.events("strategy_trapped").size(), 1u);
    expect_same_targets(w, bad);
    expect_same_targets(w, constant_strategy(0.5, 2), 4);
    w.check_replays();

    // 重启不会让出过错的策略自己又跑起来
    w.start();
    w.advance(3 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "reduce_only");
    EXPECT_EQ(w.account(102)["state"], "active");
}

// ---- 运维命令 ----

TEST(EndToEnd, OperatorCommands) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.strategy(4, 102, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101) && w.holds(102); }));
    const std::string held = w.position(101);

    EXPECT_EQ(w.cmd("halt", "strategy:3").status, 200u);
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "halted");
    EXPECT_EQ(w.position(101), held); // 停机不动仓位
    EXPECT_EQ(w.account(102)["state"], "active");

    EXPECT_EQ(w.cmd("flatten", "account:101").status, 200u);
    ASSERT_TRUE(w.advance_until([&] { return !w.holds(101); }));
    EXPECT_TRUE(w.holds(102));

    // 两道锁都要解：策略停机和账户平仓是分开记的
    EXPECT_EQ(w.cmd("resume", "account:101").status, 200u);
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "halted");
    EXPECT_EQ(w.cmd("resume", "strategy:3").status, 200u);
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));

    // 停用：先平仓，旧目标不再生效，重启也不会自己活过来
    EXPECT_EQ(w.cmd("disable", "strategy:3").status, 200u);
    ASSERT_TRUE(w.advance_until([&] { return !w.holds(101); }));
    w.advance(3 * kMinuteNs);
    EXPECT_FALSE(w.holds(101));
    w.stop();
    w.start();
    w.advance(3 * kMinuteNs);
    EXPECT_FALSE(w.holds(101));
    EXPECT_EQ(w.account(101)["disabled"], true);
    EXPECT_TRUE(w.holds(102));
    EXPECT_EQ(w.cmd("enable", "strategy:3").status, 200u);
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));

    EXPECT_EQ(w.cmd("reduce-only", "venue:binance_um").status, 200u);
    w.advance(kMinuteNs);
    EXPECT_EQ(w.account(102)["state"], "reduce_only");
    EXPECT_EQ(w.cmd("resume", "venue:binance_um").status, 200u);
    EXPECT_EQ(w.cmd("halt", "all").status, 200u);
    w.advance(kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "halted");
    EXPECT_EQ(w.account(102)["state"], "halted");
    w.stop();
    EXPECT_FALSE(w.events("admin_cmd").empty());
    w.check_replays();
}

TEST(EndToEnd, AdminRefusesWrongScopesAndForeignRequests) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    w.advance(kMinuteNs);
    for (const auto& [cmd, scope] : std::vector<std::pair<std::string, std::string>>{
             {"halt", "strategy:9"}, // 没有这个策略
             {"halt", "account:3"},  // 策略号写成了账户号
             {"halt", "strategy:"},
             {"halt", "strategy:3x"},
             {"halt", "strategy:0"},
             {"halt", "strategy:4294967299"}, // 截断成 3 就停错了
             {"halt", "venue:okx"},
             {"halt", "venue:hyperliquid"}, // 有这个场所，但没有账户在上面
             {"halt", ""},
             {"disable", "all"},
             {"enable", "account:101"},
             {"stop", "all"}})
        EXPECT_EQ(w.cmd(cmd, scope).status, 400u) << cmd << " " << scope;
    for (const char* body : {"", "[]", "{", R"({"cmd":"halt"})", R"({"cmd":1,"scope":"all"})",
                             R"({"cmd":"halt","scope":"all","x":1})"})
        EXPECT_EQ(w.http("POST", "/cmd", body).status, 400u) << body;
    const std::string halt = R"({"cmd":"halt","scope":"all"})";
    EXPECT_EQ(w.http("POST", "/cmd", halt, {{"Host", "evil.example:80"}}).status, 403u);
    EXPECT_EQ(w.http("GET", "/state", "", {{"Host", "evil.example"}}).status, 403u);
    EXPECT_EQ(w.http("POST", "/cmd", halt, {{"Origin", "http://127.0.0.1"}}).status, 403u);
    EXPECT_EQ(w.http("POST", "/cmd", halt, {{"Content-Type", "text/plain"}}).status, 415u);
    EXPECT_EQ(w.http("GET", "/cmd").status, 405u);
    EXPECT_EQ(w.http("OPTIONS", "/cmd").status, 405u); // 跨站预检得不到放行
    EXPECT_EQ(w.http("POST", "/state", halt).status, 405u);
    EXPECT_EQ(w.http("GET", "/").status, 404u);
    w.advance(kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active"); // 上面没有一条生效
}

// 两个场所的指标接在同一页里。
TEST(EndToEnd, MetricsPageIsValidWithTwoVenues) {
    World w;
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    json third = ref["instruments"][0];
    third["id"] = 3;
    third["venue"] = "hyperliquid";
    third["symbol"] = "BTC";
    ref["instruments"].push_back(third);
    put(w.root / "refdata.json", ref.dump());
    w.config["venues"].push_back(
        {{"name", "hyperliquid"}, {"gateway", "fake"}, {"instruments", json::array({3})}});
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    w.advance(kMinuteNs);
    ASSERT_EQ(w.fakes.size(), 2u);

    const std::string m = w.http("GET", "/metrics").body;
    for (const char* want :
         {"quant_trader_heartbeat_age_seconds{thread=\"core\"} ",
          "quant_trader_heartbeat_age_seconds{thread=\"io-binance_um\"} ",
          "quant_trader_queue_depth{from=\"strategy\",to=\"core\"} 0",
          "quant_trader_queue_dropped_total{from=\"io-binance_um\",to=\"recorder\"} 0",
          "quant_trader_latency_seconds_count{stage=\"core_to_gateway\"} ",
          "quant_trader_circuit{account=\"101\",strategy=\"3\"} 0",
          "quant_gateway_commands_total{venue=\"binance_um\"} 0",
          "quant_gateway_commands_total{venue=\"hyperliquid\"} 0",
          "quant_trader_orders_total{account=\"101\",strategy=\"3\"} "})
        EXPECT_NE(m.find(want), std::string::npos) << want;
    // 每个指标的 TYPE 只能出现一次，否则 Prometheus 整页都不收
    std::set<std::string> types;
    std::istringstream lines(m);
    for (std::string line; std::getline(lines, line);)
        if (line.starts_with("# TYPE "))
            EXPECT_TRUE(types.insert(line.substr(7, line.find(' ', 7) - 7)).second) << line;
}

// ---- 策略目录 ----

TEST(EndToEnd, StrategiesComeAndGoWhileRunning) {
    World w;
    w.start();
    w.advance(kMinuteNs);
    EXPECT_TRUE(w.account(101).is_null());
    w.strategy(3, 101, constant_strategy(0.5));
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.remove_strategy(3); // 目录没了：先平仓，平完才卸载
    ASSERT_TRUE(w.advance_until([&] { return w.account(101).is_null(); }));
    EXPECT_TRUE(w.saved_paper(101)["positions"].empty());
    w.strategy(3, 101, constant_strategy(-0.5)); // 同一个号再来，从零持仓开始
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    EXPECT_LT(std::stod(w.position(101)), 0);
    w.stop();
    EXPECT_EQ(w.events("strategy_loaded").size(), 2u);
    EXPECT_EQ(w.events("strategy_unloaded").size(), 1u);
    w.check_replays();
}

// 清单变了（换账户、换模块）：先平仓，再按新的加载。旧账户不能留在任何地方。
TEST(EndToEnd, ChangedManifestMovesTheStrategy) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.strategy(3, 102, constant_strategy(0.5)); // 换账户
    ASSERT_TRUE(w.advance_until([&] { return w.holds(102); }));
    EXPECT_TRUE(w.account(101).is_null());
    EXPECT_TRUE(w.saved_paper(101)["positions"].empty());
    w.strategy(3, 102, constant_strategy(-0.5)); // 换模块
    ASSERT_TRUE(w.advance_until([&] {
        const std::string p = w.position(102);
        return !p.empty() && std::stod(p) < 0;
    }));
    w.remove_strategy(3);
    ASSERT_TRUE(w.advance_until([&] { return w.account(102).is_null(); }));
    EXPECT_TRUE(w.saved_paper(102)["positions"].empty());
    EXPECT_EQ(w.http("GET", "/metrics").body.find("account=\"102\""), std::string::npos);
    for (const char* scope : {"account:101", "account:102", "strategy:3"})
        EXPECT_EQ(w.cmd("halt", scope).status, 400u) << scope;
    w.stop();
    EXPECT_EQ(w.events("strategy_loaded").size(), 3u);
    EXPECT_EQ(w.events("strategy_unloaded").size(), 3u);
    w.check_replays();
}

TEST(EndToEnd, AnAccountServesOnlyOneStrategy) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.strategy(4, 101, constant_strategy(-0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["strategy_id"], 3);
    EXPECT_GT(std::stod(w.position(101)), 0);
    w.stop();
    const auto refused = w.events("strategy_rejected");
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0]["scope"], "strategy:4");
}

// 要的历史够长，可是场所那边中间缺了两小时：策略要再等等才开口，这也要说出来。
TEST(EndToEnd, ShortHistoryIsReported) {
    World w;
    w.config["history_minutes"] = 169 * 60;
    w.before_start = [](FakeGateway& g) {
        for (int i = 0; i < 120; ++i)
            g.drop_bar(1, kNoon - kDay + i * kMinuteNs);
    };
    w.strategy(3, 101, bytes_of(QUANT_SEED_WASM));
    w.start();
    w.advance(2 * kMinuteNs);
    w.stop();
    const auto told = w.events("short_history");
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0]["detail"]["need_minutes"], 168 * 60);
    EXPECT_EQ(told[0]["detail"]["have_minutes"], 167 * 60);
}

// 历次名单里早就下架的品种，这台机器没有列出来：当作没有行情，不为它干等。策略给它的 0 不能发给
// 核心线程，那边没有它的价格，会让整组目标都等到作废。给它的不是 0，说明策略以为能买卖，要停下来。
TEST(EndToEnd, ARollingStrategyDoesNotWaitForInstrumentsWeDoNotTrade) {
    World w;
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    for (int id : {3, 4}) {
        json gone = ref["instruments"][0];
        gone["id"] = id;
        gone["symbol"] = "GONE" + std::to_string(id);
        ref["instruments"].push_back(gone);
    }
    put(w.root / "refdata.json", ref.dump());
    w.strategy(3, 101, basket_strategy(2, 0.25, 3), {1, 2, 3});
    w.strategy(4, 102, basket_strategy(3, 0.25, 4), {1, 2, 3, 4});
    w.start();
    // 历史线一补完就预热；12:01 收盘的线一到就算，不等 bar_wait
    w.advance(kMinuteNs + 5 * kSecondNs);
    EXPECT_EQ(w.account(101)["phase"], "active");
    w.advance(2 * kMinuteNs); // 挂单两分钟没成交就吃单
    EXPECT_GT(std::stod(w.position(101, 1)), 0);
    EXPECT_GT(std::stod(w.position(101, 2)), 0);
    w.stop();
    EXPECT_TRUE(w.events("strategy_rejected").empty());
    const auto trapped = w.events("strategy_trapped");
    ASSERT_EQ(trapped.size(), 1u);
    EXPECT_EQ(trapped[0]["scope"], "strategy:4");
    EXPECT_NE(trapped[0]["detail"]["why"].get<std::string>().find("给品种 3 设了目标"),
              std::string::npos)
        << trapped[0];
    const auto calls = w.calls();
    ASSERT_GE(calls.size(), 61u);
    for (const auto& c : calls)
        EXPECT_EQ(c.head.n_bars, 2u);
    w.check_replays();
}

// 名单会变的策略：有移出、移回、下架，还有一段结束的时候进程正好没开着。回测的行情只有在名单里的
// 那几段，网关的一直都有。两边看到的输入、每一刻算数的目标，要逐位相同。
TEST(EndToEnd, MembersComeAndGoExactlyAsInTheBacktest) {
    const std::int64_t start = kNoon + 3 * kHourNs + 30 * kMinuteNs; // 中间跨过 16:00 的资金费
    const std::int64_t first = start - kHourNs;
    auto at = [&](int minute) { return start + minute * kMinuteNs; };
    const std::int64_t stopped = at(40), restarted = at(45), end = at(53);
    const std::map<std::uint32_t, std::vector<Member>> members = {
        {2, {{at(-30), at(10)}, {at(20), INT64_MAX}}}, // 移出，又移回
        {3, {{at(-9000), at(30)}}},                    // 下架，从此没有行情
        {4, {{at(-9000), at(42)}}},                    // 移出的时候进程没开着，行情还有。
                                    // 停机之前的名单里还没写它要走，重启时换了新的一份
        {5, {{at(-9000), at(42)}}},      // 下架的时候进程没开着
        {6, {{at(-90'000), at(-9000)}}}, // 早就走了，配置里没有它，也没有行情
    };
    const std::int64_t alone = at(15); // 这一分钟只有品种 2 有线，它又不在名单里：不该为它调用一次

    World w(start);
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    for (int id : {3, 4, 5, 6}) {
        json more = ref["instruments"][1];
        more["id"] = id;
        more["symbol"] = "COIN" + std::to_string(id);
        ref["instruments"].push_back(more);
    }
    for (auto& i : ref["instruments"])
        if (const auto m = members.find(i["id"]); m != members.end())
            for (const auto& [from, to] : m->second)
                i["members"].push_back({from, to == INT64_MAX ? json() : json(to)});
    json old = ref;
    old["instruments"][3]["members"][0][1] = nullptr;
    put(w.root / "refdata.json", old.dump());
    w.config["venues"][0]["instruments"] = {1, 2, 3, 4, 5};
    auto dropped = [&](std::uint32_t id, std::int64_t t) {
        return (id == 3 && t >= at(30)) || (id == 5 && t >= at(42)) || (id != 2 && t == alone);
    };
    w.before_start = [&](FakeGateway& g) {
        for (std::uint32_t id = 1; id <= 5; ++id)
            for (std::int64_t t = first; t < end; t += kMinuteNs)
                if (dropped(id, t))
                    g.drop_bar(id, t);
    };
    const auto wasm = share_strategy(6, 0.5);
    w.strategy(3, 101, wasm, {1, 2, 3, 4, 5, 6});
    w.start();
    w.advance(stopped - start);
    for (std::uint32_t id : {1, 2, 4, 5})
        EXPECT_GT(std::stod(w.position(101, id)), 0) << id;
    EXPECT_EQ(std::stod(w.position(101, 3)), 0);
    w.stop();
    w.check_replays(); // 核心日志要用当时的品种表重放
    const std::string before = w.core_logs().at(0);
    put(w.root / "refdata.json", ref.dump());
    *w.now = restarted;
    w.start();
    w.advance(end - restarted);
    EXPECT_EQ(std::stod(w.position(101, 4)), 0);
    EXPECT_GT(std::stod(w.position(101, 5)), 0); // 没有行情，平不掉；也不能拖累别的
    w.stop();
    EXPECT_TRUE(w.events("strategy_trapped").empty());
    EXPECT_TRUE(w.events("bar_too_late").empty());

    const Config c = w.load();
    for (const auto& i : c.refdata) {
        if (i.id == 6)
            continue; // 要跑的这段时间它一直不在名单里，回测不要求有它的目录
        write_columns(w, i, first, end,
                      [&](std::int64_t t) { return i.next_listed(t) == t && !dropped(i.id, t); });
    }
    put(w.root / "share.wasm", {wasm.begin(), wasm.end()});
    backtest::Params p;
    p.strategy = w.root / "share.wasm";
    p.data = w.root / "col";
    p.refdata = w.root / "refdata.json";
    p.capital = 10'000 * kMoneyOne;
    p.input_log = w.root / "back.log";
    const auto back = backtest::run(p);

    auto input = [](World::Call call) { // 持仓比例不比：成交的时刻不一样
        for (auto& b : call.bars)
            b.position_weight = 0;
        return std::string(reinterpret_cast<const char*>(call.bars.data()),
                           call.bars.size() * sizeof call.bars[0]);
    };
    std::map<std::int64_t, std::string> theirs;
    for (auto& call : World::calls_in(p.input_log))
        theirs[call.head.now_ns] = input(std::move(call));
    std::set<std::int64_t> seen;
    for (const auto& call : w.calls()) {
        const std::int64_t now = call.head.now_ns;
        ASSERT_TRUE(theirs.contains(now)) << (now - start) / kMinuteNs;
        EXPECT_TRUE(input(call) == theirs[now]) << (now - start) / kMinuteNs;
        seen.insert(now);
    }
    EXPECT_EQ(seen.size(), theirs.size()); // 停着的那几分钟，重启后预热时也看到了
    EXPECT_FALSE(seen.contains(alone + kMinuteNs));

    // 回测只记变化的，核心线程每次都收到。把两边都展开成「这一刻每个品种的目标」再比
    using Standing = std::map<std::uint32_t, std::uint64_t>;
    std::map<std::int64_t, Standing> changes, sent;
    for (const auto& t : back.targets)
        changes[t.ts_ns][t.instrument_id] = std::bit_cast<std::uint64_t>(t.weight);
    std::int64_t now = 0;
    for (const auto& log : w.core_logs())
        for (const auto& m : read_log(log))
            if (auto* tick = std::get_if<Tick>(&m))
                now = tick->now_ns;
            else if (auto* t = std::get_if<TargetWeight>(&m)) {
                sent[t->bar_close_ns][t->instrument_id] = std::bit_cast<std::uint64_t>(t->weight);
                // 名单里的都齐了就算，不等名单外的
                EXPECT_LT(now, t->bar_close_ns + c.bar_wait_ns);
                EXPECT_FALSE(t->instrument_id == 5 && t->bar_close_ns > restarted);
            }
    Standing backtest;
    std::size_t compared = 0;
    auto next = changes.begin();
    for (const auto& [t, legs] : sent) {
        for (; next != changes.end() && next->first <= t; ++next)
            for (const auto& [id, weight] : next->second)
                backtest[id] = weight;
        for (const auto& [id, weight] : legs) {
            EXPECT_EQ(weight, backtest.at(id)) << id << " " << (t - start) / kMinuteNs;
            ++compared;
        }
        // 回测这一刻有变化的，这边也要说到
        if (const auto change = changes.find(t); change != changes.end())
            for (const auto& [id, weight] : change->second)
                EXPECT_TRUE(legs.contains(id)) << id << " " << (t - start) / kMinuteNs;
    }
    EXPECT_GT(compared, 150u);
    EXPECT_TRUE(sent.at(at(10)).contains(2) && sent.at(at(30)).contains(3));
    EXPECT_FALSE(sent.at(at(19)).contains(2)); // 平完了就不再说
    EXPECT_TRUE(sent.at(at(46)).contains(4));  // 停机时走掉的，重启后补的 0

    // 重放的结果带上成员段，对齐测试靠它知道 0 该不该少
    backtest::write(backtest::replay(p.strategy, w.input_logs().at(0), p.refdata), w.root / "re");
    const json doc = json::parse(read_all((w.root / "re/replay.json").string()));
    EXPECT_EQ(doc["members"].size(), 5u);
    EXPECT_EQ(doc["members"]["2"], (json{{at(-30), at(10)}, {at(20), nullptr}}));
    fs::remove(before);
    w.check_replays();
}

// 模拟账户换了策略：新策略从自己的 capital 开始，不是接着用上一个亏剩下的。
TEST(EndToEnd, ANewStrategyDoesNotInheritTheOldOnesLosses) {
    World w;
    w.strategy(3, 101, flip_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.advance(3 * kMinuteNs);
    w.remove_strategy(3);
    ASSERT_TRUE(w.advance_until([&] { return w.account(101).is_null(); }));
    const Money capital = 10'000 * kMoneyOne;
    const Money left = w.saved_paper(101)["cash"];
    ASSERT_LT(left, capital); // 手续费和滑点
    w.strategy(4, 101, constant_strategy(0));
    ASSERT_TRUE(w.advance_until([&] { return !w.account(101).is_null(); }));
    w.advance(3 * kMinuteNs);
    w.stop();
    std::size_t rows = 0;
    for (const auto& e : w.results("equity"))
        if (e["strategy_id"] == 4) {
            EXPECT_EQ(e["equity"], capital);
            EXPECT_EQ(e["fees"], 0);
            ++rows;
        }
    EXPECT_GE(rows, 2u);
    const auto told = w.events("paper_reset");
    ASSERT_EQ(told.size(), 2u); // 第一次发钱也算
    EXPECT_EQ(told[1]["detail"]["from_strategy"], 3);
    EXPECT_EQ(told[1]["detail"]["cash"], left);
    w.check_replays();
}

// 早先的 paper-<账户>.json 没写钱是哪个策略的。升级以后还是同一个策略，钱和参照点都要接着用：
// 只重置钱的话，赚过的那部分凭空没了，亏损和回撤一起超限，而解锁不改参照点，解了又锁。
TEST(EndToEnd, AnOldPaperSaveKeepsItsMoneyAndItsMarks) {
    World w;
    w.strategy(3, 101, constant_strategy(0)); // 空仓
    w.start();
    w.advance(2 * kMinuteNs);
    w.stop();
    const Money earned = 12'000 * kMoneyOne;
    json paper = w.saved_paper(101);
    paper.erase("strategy_id");
    paper["cash"] = earned;
    put(w.root / "state/paper-101.json", paper.dump());
    json saved = json::parse(read_all((w.root / "state/state.json").string()));
    saved["accounts"]["101"]["marks"]["peak"] = earned;
    saved["accounts"]["101"]["marks"]["day_start"] = earned;
    put(w.root / "state/state.json", saved.dump());

    w.start();
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_EQ(std::stod(w.account(101)["equity"].get<std::string>()), 12'000);
    w.remove_strategy(3); // 之后真的换了策略，照样重置
    ASSERT_TRUE(w.advance_until([&] { return w.account(101).is_null(); }));
    w.strategy(4, 101, constant_strategy(0));
    ASSERT_TRUE(w.advance_until([&] { return !w.account(101).is_null(); }));
    w.advance(kMinuteNs);
    EXPECT_EQ(std::stod(w.account(101)["equity"].get<std::string>()), 10'000);
    w.stop();
    const auto told = w.events("paper_reset");
    ASSERT_EQ(told.size(), 2u); // 第一次发钱，和最后换策略
    EXPECT_EQ(told[1]["detail"]["from_strategy"], 3);
}

TEST(EndToEnd, ManifestThatDisagreesWithTheModuleIsNotRun) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5, 1), {1, 2}); // 模块只声明了品种 1
    w.start();
    w.advance(3 * kMinuteNs);
    EXPECT_TRUE(w.account(101).is_null());
    w.stop();
    EXPECT_EQ(w.events("strategy_rejected").size(), 1u); // 每分钟扫一遍，但同样的话只说一次
}

// 实盘账户要写 mode=live，要有签名；签名一过期就平仓下线，而且记一笔降级让同步程序带回去。
TEST(EndToEnd, LiveAccountIsFlattenedWhenItsApprovalExpires) {
    World w;
    w.go_live();
    const std::int64_t expires = kNoon + 6 * kMinuteNs + 10 * kSecondNs;
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, expires);
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return !w.fake->received().empty(); }));
    w.advance(kNoon + 5 * kMinuteNs - *w.now);
    EXPECT_FALSE(w.account(101).is_null());
    w.advance(4 * kMinuteNs);
    EXPECT_TRUE(w.account(101).is_null());
    w.stop();
    EXPECT_FALSE(fs::is_empty(w.root / "strategies/demotions"));
    w.check_replays();
}

// 续签在过期前 20 秒同步过来，而下一次扫描在过期之后。不能拿旧签名的期限把它平掉。
TEST(EndToEnd, RenewalBetweenTwoScansIsHonoured) {
    World w;
    w.go_live();
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + 6 * kMinuteNs + 30 * kSecondNs);
    w.start();
    w.advance(kNoon + 6 * kMinuteNs + 10 * kSecondNs - *w.now);
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, *w.now + 90 * kDay);
    w.advance(5 * kMinuteNs);
    EXPECT_FALSE(w.account(101).is_null());
    EXPECT_EQ(w.account(101)["state"], "active");
    w.stop();
    EXPECT_TRUE(fs::is_empty(w.root / "strategies/demotions"));
    EXPECT_TRUE(w.events("strategy_retiring").empty());
    EXPECT_TRUE(w.events("strategy_rejected").empty());
}

// ---- 模拟盘的模块谁都能塞进来，它再坏也只能停它自己 ----

// 模块崩的时候留下一段不是 UTF-8 的说明，加载时、调用时各一个；另外一个实盘策略的 approval.json
// 里钥匙号写的是汉字，报错时会从半个字中间切开。以前写日志时抛出去没人接，整个进程退出，
// 坏模块还在目录里，重启又退。
TEST(EndToEnd, GarbledTextFromAModuleOnlyStopsThatModule) {
    World w;
    w.go_live();
    w.config["accounts"].push_back(
        {{"account_id", 103}, {"venue", "binance_um"}, {"mode", "paper"}});
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + kDay);
    w.strategy(4, 102, garbled_strategy(true));
    w.strategy(5, 103, garbled_strategy(false));
    w.strategy(6, 101, constant_strategy(0.5), {1}, true, kNoon + kDay);
    const fs::path file = w.root / "strategies/strategies.d/6/approval.json";
    json bad = json::parse(read_all(file.string()));
    bad["key_id"] = "汉字汉字汉字汉字";
    put(file, bad.dump());
    for (int boot = 0; boot < 2; ++boot) {
        w.start();
        w.advance(3 * kMinuteNs);
        EXPECT_EQ(w.account(101)["state"], "active");
        EXPECT_TRUE(w.account(102).is_null());
        EXPECT_EQ(w.account(103)["state"], "reduce_only");
        w.stop();
    }
    EXPECT_EQ(w.events("strategy_rejected").size(), 4u); // 两次启动，每次 4 号和 6 号各一条
    EXPECT_EQ(w.events("strategy_trapped").size(), 2u);
}

// 两个没有签名、编译要十秒的模块。以前直接在策略线程上编：心跳停住，看门狗把整个进程杀掉，实盘的
// 仓位没人管，重启以后又是同一个模块。而且编完才发现不对的话，下一分钟还要再编。
TEST(EndToEnd, ModulesThatTakeForeverToCompileDoNotTouchLiveTrading) {
    World w;
    w.go_live();
    w.count_trials();
    w.strategy(3, 101, flip_strategy(0.5), {1}, true, kNoon + kDay);
    w.start();
    w.advance(2 * kMinuteNs);

    EXPECT_LT(longest_silence(w,
                              [&] {
                                  // 目录里排在实盘策略前面
                                  w.strategy(1, 102, slow_to_compile_strategy(1));
                                  w.strategy(2, 102, slow_to_compile_strategy(2));
                                  w.advance(8 * kMinuteNs);
                              }),
              5.0);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_TRUE(w.account(102).is_null());
    EXPECT_EQ(metric(w.http("GET", "/metrics").body,
                     "quant_trader_late_targets_total{account=\"101\",strategy=\"3\"}"),
              0);
    w.stop();
    EXPECT_EQ(w.trials(), 2); // 扫了八九遍目录，每个模块只试一次；实盘的有签名，不用试
    const auto refused = w.events("strategy_rejected");
    ASSERT_EQ(refused.size(), 2u);
    for (const auto& e : refused)
        EXPECT_NE(e["detail"]["why"].get<std::string>().find("编译太慢"), std::string::npos) << e;
    // 部署前的检查也说得出来，不会自己陷进去
    const std::string list = check(w.load(), *w.now);
    EXPECT_NE(list.find("策略 1：不会加载。模块编译太慢"), std::string::npos) << list;
    EXPECT_NE(list.find("策略 3：账户 101"), std::string::npos) << list;
}

// 编得快、跑得慢的模块：每条指令都在等内存，指令数还没超，加载一次、调用一次就能各占十几秒。
// 以前加载时跑的三处、调用时跑的两处都没有限时，心跳一停，结果和编得慢的一样。
TEST(EndToEnd, ModulesThatRunForTooLongDoNotTouchLiveTrading) {
    World w;
    w.go_live();
    w.config["accounts"].push_back(
        {{"account_id", 103}, {"venue", "binance_um"}, {"mode", "paper"}});
    w.strategy(3, 101, flip_strategy(0.5), {1}, true, kNoon + kDay);
    w.start();
    w.advance(2 * kMinuteNs);
    EXPECT_LT(longest_silence(w,
                              [&] {
                                  w.strategy(1, 102, slow_memory_strategy(35'000, 0));
                                  w.strategy(2, 103, slow_memory_strategy(0, 45'000));
                                  w.advance(5 * kMinuteNs);
                              }),
              5.0);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_EQ(metric(w.http("GET", "/metrics").body,
                     "quant_trader_late_targets_total{account=\"101\",strategy=\"3\"}"),
              0);
    EXPECT_TRUE(w.account(102).is_null());             // 没装上
    EXPECT_EQ(w.account(103)["state"], "reduce_only"); // 装上了，预热的第一次调用就停了
    w.stop();
    for (const auto& [kind, scope] : {std::pair{"strategy_rejected", "strategy:1"},
                                      std::pair{"strategy_trapped", "strategy:2"}}) {
        const auto told = w.events(kind);
        ASSERT_EQ(told.size(), 1u) << kind;
        EXPECT_EQ(told[0]["scope"], scope);
        EXPECT_NE(told[0]["detail"]["why"].get<std::string>().find("跑得太久"), std::string::npos)
            << told[0];
    }
    const std::string list = check(w.load(), *w.now); // 部署前的检查也限时
    EXPECT_NE(list.find("策略 1：不会加载。"), std::string::npos) << list;
    EXPECT_NE(list.find("跑得太久"), std::string::npos) << list;
}

// 策略线程正被一个坏模块占着，网关一口气补进来七万根线：真网关启动时、断线久了以后都会这样。
// 以前这条队列只有 65536 格，满了进程就退出，重启又从头补，还是这个模块，永远起不来。
TEST(EndToEnd, ABurstOfHistoryWhileAModuleIsLoadingIsNotLost) {
    constexpr std::int64_t kOutage = 35'000 * kMinuteNs; // 两个品种
    World w;
    w.go_live();
    const auto wasm = constant_strategy(0.5);
    w.strategy(3, 101, wasm, {1}, true, kNoon + 2 * kOutage);
    w.start();
    w.fake->set_down(true);
    w.step_ns = kOutage;
    w.advance(kOutage);
    w.strategy(1, 102, slow_memory_strategy(35'000, 0));
    *w.now += kMinuteNs; // 到点扫目录：试编，然后加载
    World::wait_until(
        [&] { // 测试自己被挤得太慢、没赶上的话，坏模块已经被拒绝了，那就只是没有撞上
            return metric(w.http("GET", "/metrics").body,
                          "quant_trader_heartbeat_age_seconds{thread=\"strategy\"}") > 0.1 ||
                   !w.events("strategy_rejected").empty();
        },
        "策略线程被占住");
    w.fake->set_down(false);
    w.step_ns = 5 * kSecondNs;
    w.advance(2 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_TRUE(w.account(102).is_null());
    w.stop();
    const auto calls = w.calls();
    EXPECT_GT(calls.size(), static_cast<std::size_t>(kOutage / kMinuteNs));
    for (std::size_t k = 1; k < calls.size(); ++k)
        ASSERT_EQ(calls[k].head.now_ns, calls[k - 1].head.now_ns + kMinuteNs);
    expect_same_targets(w, wasm);
}

// 编得过、但和清单对不上的，记住结果，不用每分钟再编一遍；清单改对了要能装上。
TEST(EndToEnd, ARefusedModuleIsTriedAgainOnlyWhenItChanges) {
    World w;
    w.count_trials();
    w.strategy(3, 101, constant_strategy(0.5), {1, 2}); // 模块只声明了品种 1
    w.start();
    w.advance(4 * kMinuteNs);
    EXPECT_TRUE(w.account(101).is_null());
    EXPECT_EQ(w.trials(), 1);
    EXPECT_TRUE(fs::is_empty(w.root / "state/inputs")); // 没装上的不留日志
    w.strategy(3, 101, constant_strategy(0.5));
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    EXPECT_EQ(w.trials(), 2);
    w.stop();
    EXPECT_EQ(w.events("strategy_rejected").size(), 1u);
}

// 子进程拉不起来：模拟盘的装不上，说清楚；实盘的不受影响。
TEST(EndToEnd, LiveStrategiesLoadEvenWhenNoTrialCanRun) {
    World w;
    w.go_live();
    w.program = (w.root / "no-such-program").string();
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + kDay);
    w.strategy(4, 102, constant_strategy(0.5));
    w.start();
    w.advance(3 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    EXPECT_TRUE(w.account(102).is_null());
    w.stop();
    const auto refused = w.events("strategy_rejected");
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0]["scope"], "strategy:4");
}

// ---- 降级 ----

namespace {
// 实盘策略 3 在账户 101 上跑着，已经在发单。
struct DemotedWorld : World {
    DemotedWorld() {
        go_live();
        strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + 90 * kDay);
        start();
        EXPECT_TRUE(advance_until([&] {
            const auto got = fake->received();
            return std::ranges::any_of(
                       got, [](const auto& c) { return c.kind == GatewayCmd::Kind::New; }) &&
                   account(101)["state"] == "active";
        }));
    }
    void demote(std::int64_t ts) const { // 同步程序就是这么记的：一个空文件
        put(root / "strategies/demotions" / ("3." + std::to_string(ts)), "");
    }
    // 两分钟之内一定扫过一遍目录。之后账户要平仓、卸载，再也没有新单
    void expect_closed_down() {
        ASSERT_TRUE(advance_until([&] { return account(101).is_null(); }, 2 * kMinuteNs));
        const auto before = fake->received().size();
        advance(20 * kMinuteNs);
        EXPECT_EQ(fake->received().size(), before) << "下线以后还在给真账户发命令";
        EXPECT_EQ(fake->open_orders(), 0u);
        EXPECT_TRUE(account(101).is_null());
        stop();
        EXPECT_EQ(events("strategy_retiring").size(), 1u);
        EXPECT_EQ(events("strategy_unloaded").size(), 1u);
        check_replays();
    }
};
} // namespace

// 降级回模拟盘，而模拟盘当初用的就是这个账户号，本机后来把它改成了实盘。
// 新清单和本机配置对不上，load 不收；在跑的那一版也不能因此接着给真账户下单。
TEST(EndToEnd, DemotionToTheSameAccountStopsLiveTrading) {
    DemotedWorld w;
    w.demote(*w.now);
    w.strategy(3, 101, constant_strategy(0.5));
    w.expect_closed_down();
}

// 降级记录先写，清单后换。中间断了电，清单还是旧的，也要停。
TEST(EndToEnd, DemotionRecordAloneStopsLiveTrading) {
    DemotedWorld w;
    w.demote(*w.now);
    w.expect_closed_down();
}

// 停用着的实盘策略也一样要下线：账户还占着，一启用就又跑起来了。
TEST(EndToEnd, DemotionAlsoRemovesADisabledLiveStrategy) {
    DemotedWorld w;
    ASSERT_EQ(w.cmd("disable", "strategy:3").status, 200u);
    w.advance(kMinuteNs);
    w.demote(*w.now);
    w.expect_closed_down();
}

// 降级以后又批准了一次：新签名晚于降级，接着跑，不平仓。
TEST(EndToEnd, ApprovalIssuedAfterTheDemotionKeepsRunning) {
    DemotedWorld w;
    w.demote(*w.now);
    w.issued_ago_ns = -1; // 比降级晚一纳秒。下一次扫描在几秒之后，不会嫌它在将来
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + 90 * kDay);
    w.advance(5 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    w.stop();
    EXPECT_TRUE(w.events("strategy_retiring").empty());
    EXPECT_TRUE(w.events("strategy_rejected").empty());
}

// 降级目录里多了一个看不懂的文件。新的不收，在跑的不动：不能因为一个文件名平掉全部实盘。
TEST(EndToEnd, UnreadableDemotionsDoNotFlattenLiveStrategies) {
    DemotedWorld w;
    put(w.root / "strategies/demotions/README", "");
    w.advance(5 * kMinuteNs);
    EXPECT_EQ(w.account(101)["state"], "active");
    w.stop();
    EXPECT_TRUE(w.events("strategy_retiring").empty());
    EXPECT_EQ(w.events("strategy_rejected").size(), 1u); // 但要说出来
}

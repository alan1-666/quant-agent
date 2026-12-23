// 端到端：假网关、真的 .wasm、模拟账户，整个进程的线程都在跑。

#include "world.hpp"

#include <bit>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <tuple>

#include <spawn.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "engine.hpp"
#include "quant/core/colfile.hpp"
#include "replay.hpp"

extern char** environ;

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
    for (const auto& e : fs::directory_iterator(w.root / "state/inputs"))
        if (e.path().filename().string().starts_with(std::to_string(strategy) + "-"))
            for (const auto& t : backtest::replay(w.root / "replay.wasm", e.path()).targets)
                replayed.emplace_back(t.ts_ns, t.instrument_id,
                                      std::bit_cast<std::uint64_t>(t.weight));
    EXPECT_FALSE(live.empty());
    EXPECT_EQ(live, replayed);
}

std::string self_path() {
#ifdef __APPLE__
    char buf[4096];
    std::uint32_t size = sizeof buf;
    return ::_NSGetExecutablePath(buf, &size) == 0 ? buf : "";
#else
    return fs::read_symlink("/proc/self/exe");
#endif
}

// 在另一个进程里跑 Child.<name>，等它自己把自己杀掉。
void run_until_killed(const std::string& name, const fs::path& dir) {
    ::setenv("QUANT_TRADER_CHILD_DIR", dir.c_str(), 1);
    std::string path = self_path(), filter = "--gtest_filter=Child." + name;
    char* argv[] = {path.data(), filter.data(), nullptr};
    pid_t pid = 0;
    ASSERT_EQ(::posix_spawn(&pid, path.c_str(), nullptr, nullptr, argv, environ), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ::unsetenv("QUANT_TRADER_CHILD_DIR");
    ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << "子进程没有按预期被杀";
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
}

// 同一段行情喂给模拟盘和回测。目标应当逐位一致；成交的时刻和价格规则不同，权益只要求很接近。
TEST(EndToEnd, PaperStaysCloseToTheBacktest) {
    const std::int64_t start = kNoon + 2 * kHourNs + 50 * kMinuteNs; // 中间跨过 16:00 的资金费
    World w(start);
    w.config["history_minutes"] = 170 * 60;
    w.strategy(3, 101, bytes_of(QUANT_SEED_WASM));
    w.start();
    w.advance(4 * kHourNs);
    const std::int64_t end = *w.now;
    EXPECT_NE(w.account(101)["funding"], "0");
    w.stop();

    const Config c = w.load();
    const std::int64_t first = start - 170 * kHourNs;
    for (const auto& i : c.refdata) {
        std::vector<std::int64_t> t, o, h, l, cl;
        std::vector<double> v;
        for (std::int64_t at = first; at < end; at += kMinuteNs) {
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
            if (at >= first) {
                ft.push_back(at);
                fr.push_back(FakeGateway::kRate);
                fp.push_back(FakeGateway::price(i, at));
            }
        DatasetWriter funding(w.root / "col/binance_um" / i.symbol / "funding");
        funding.add("funding_time_ns", std::span<const std::int64_t>(ft));
        funding.add("rate", std::span<const std::int64_t>(fr));
        funding.add("price", std::span<const std::int64_t>(fp));
        funding.finish();
    }
    backtest::Params p;
    p.strategy = QUANT_SEED_WASM;
    p.data = w.root / "col";
    p.refdata = w.root / "refdata.json";
    p.capital = 10'000 * kMoneyOne;
    const auto back = backtest::run(p);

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
    const fs::path dir =
        fs::temp_directory_path() / ("quant_trader_kill_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    ASSERT_NO_FATAL_FAILURE(run_until_killed("HoldsAPositionAndDies", dir));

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

    // 两次启动的日志都能重放。被杀的那次，输出最多少一个结尾
    ASSERT_EQ(w.core_logs().size(), 2u);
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
    std::int64_t last = 0;
    for (const auto& e : fs::directory_iterator(w.root / "state/inputs")) {
        wasm::InputLogReader r(e.path());
        while (r.next()) {
            if (r.is_boot())
                continue;
            std::int64_t now = 0;
            std::memcpy(&now, r.input().data(), sizeof now);
            if (last)
                EXPECT_EQ(now, last + kMinuteNs);
            last = now;
        }
    }
    EXPECT_GT(last, to);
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
    for (const auto& e : fs::directory_iterator(w.root / "state/inputs")) {
        wasm::InputLogReader r(e.path());
        while (r.next())
            if (!r.is_boot()) {
                wasm::layout::InputHeader h{};
                std::memcpy(&h, r.input().data(), sizeof h);
                bars[h.now_ns] = h.n_bars;
            }
    }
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

    const std::string m = w.http("GET", "/metrics").body;
    for (const char* want :
         {"quant_trader_heartbeat_age_seconds{thread=\"core\"} ",
          "quant_trader_heartbeat_age_seconds{thread=\"io-binance_um\"} ",
          "quant_trader_queue_depth{from=\"strategy\",to=\"core\"} 0",
          "quant_trader_queue_dropped_total{from=\"io-binance_um\",to=\"recorder\"} 0",
          "quant_trader_latency_seconds_count{stage=\"core_to_gateway\"} ",
          "quant_trader_circuit{account=\"101\",strategy=\"3\"} 0",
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
    w.config["accounts"][0] = {{"account_id", 101},
                               {"venue", "binance_um"},
                               {"mode", "live"},
                               {"gateway", json::object()}};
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

// 单个零件的测试：配置、存盘、模拟盘撮合、录制、结果文件、看门狗。整个进程的见 e2e_test.cpp。

#include "world.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <system_error>
#include <thread>
#include <utility>

#include "admin.hpp"
#include "check.hpp"
#include "paper_gateway.hpp"
#include "recorder.hpp"
#include "results.hpp"
#include "state.hpp"
#include "strategies.hpp"
#include "trial_compile.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::trader;
using namespace quant::trader::test;

namespace {

template <class F> void throws_with(const std::string& why, F f) {
    try {
        f();
        ADD_FAILURE() << "应该报错：" << why;
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
    }
}

} // namespace

// ---- 配置 ----

// 三家场所的品种都有。样例要一克隆下来就能跑，所以它用的品种表也在仓库里。
constexpr const char* kThreeVenues = QUANT_REPO "/config/trader.refdata.example.json";

// 仓库里的样例，路径换到临时目录里。
void use_example(World& w, const char* name) {
    w.config = json::parse(read_all(std::string(QUANT_REPO "/config/") + name));
    w.config["refdata"] = kThreeVenues;
    for (const char* d : {"strategies", "state", "record", "results"})
        w.config[d + std::string("_dir")] = w.root / d;
}

TEST(TraderConfig, ExampleLoads) {
    World w;
    use_example(w, "trader.example.json");
    const json example = json::parse(read_all(QUANT_REPO "/config/trader.example.json"));
    EXPECT_EQ(std::string(QUANT_REPO "/") + example["refdata"].get<std::string>(), kThreeVenues);
    const Config c = w.load();
    ASSERT_EQ(c.venues.size(), 3u);
    ASSERT_EQ(c.accounts.size(), 3u);
    for (const auto& [id, a] : c.accounts) // 样例里不许有实盘
        EXPECT_EQ(a.mode, approval::Mode::Paper) << id;
    // 要得最多的日线策略声明 81 根，开始被调用以后自己还要再攒 95 天；Hyperliquid 只给最近
    // 5000 根分钟线
    EXPECT_GE(c.venues[0].history_minutes, (81 + 95) * 1440);
    EXPECT_LT(c.venues[1].history_minutes, 5000);
    EXPECT_EQ(c.market_of(c.venues[1], kNoon).bars_from_ns,
              kNoon - c.venues[1].history_minutes * kMinuteNs);
}

// 实盘样例：凭证换成现场写的假文件，--check 要认得出来，也要挑得出错。
TEST(TraderCheck, LiveExampleAndItsMistakes) {
    const std::int64_t now = utc_now_ns(); // 网关自己看真的时间
    World w(now);
    use_example(w, "trader.live.example.json");
    auto secret = [&](const char* name, const json& body) {
        put(w.root / name, body.dump());
        fs::permissions(w.root / name, fs::perms::owner_read | fs::perms::owner_write);
        return (w.root / name).string();
    };
    const std::string key(64, '1');
    auto& accounts = w.config["accounts"];
    accounts[0]["gateway"]["credentials_file"] =
        secret("binance.json", {{"api_key", "K"}, {"secret", "TOPSECRET"}});
    accounts[1]["gateway"]["credentials_file"] = secret("hl.json", {{"private_key", key}});
    accounts[2]["gateway"]["credentials_file"] = secret("uni.json", {{"private_key", key}});
    auto& chain = w.config["venues"][2]["options"];
    chain["nodes_file"] = secret("nodes.json", {{"nodes", {"https://node.example/key"}}});
    chain["journal_dir"] = w.root / "journal";
    fs::create_directories(w.root / "journal");
    w.config["public_keys"] = {w.key->public_hex()};
    const json good = w.config;

    w.strategy(3, 7, constant_strategy(0.5), {1}, true, now + kDay);
    w.strategy(4, 7, constant_strategy(0.5), {1}, true, now + kDay); // 账户被占了
    w.strategy(5, 8, constant_strategy(0.5), {1}, true, now + kDay); // 不是这个场所的品种
    const std::string list = check(w.load(), now);
    EXPECT_NE(list.find("账户 7：binance_um，实盘"), std::string::npos) << list;
    EXPECT_NE(list.find("策略 3：账户 7，资金 10000"), std::string::npos) << list;
    EXPECT_NE(list.find("策略 4：不会加载。账户 7 已经被策略 3 占用"), std::string::npos) << list;
    EXPECT_NE(list.find("策略 5：不会加载。"), std::string::npos) << list;
    EXPECT_EQ(list.find("TOPSECRET"), std::string::npos);
    EXPECT_TRUE(fs::is_empty(w.root / "journal")); // 只看，不占交易流水的锁
    EXPECT_FALSE(fs::exists(w.root / "state"));

    auto bad = [&](const std::string& why, auto change) {
        w.config = good;
        change();
        throws_with(why, [&] { check(w.load(), now); });
    };
    bad("binance_um", [&] { w.config["venues"][0]["options"] = json::object(); });
    bad("打不开",
        [&] { w.config["accounts"][0]["gateway"]["credentials_file"] = w.root / "nothing.json"; });
    bad("journal", [&] { w.config["venues"][2]["options"]["journal_dir"] = w.root / "none"; });
    bad("不是目录", [&] { w.config["state_dir"] = w.root / "hl.json"; });
    fs::create_directories(w.root / "readonly");
    fs::permissions(w.root / "readonly", fs::perms::owner_read | fs::perms::owner_exec);
    if (::geteuid() != 0) { // root 哪里都写得进去
        bad("写不进去", [&] { w.config["record_dir"] = w.root / "readonly/record"; });
        bad("写不进去",
            [&] { w.config["venues"][2]["options"]["journal_dir"] = w.root / "readonly"; });
        // 目录能写，里面的文件是别的用户留下的
        for (const char* left : {"journal/uniswap_v3-42161-0x1.jsonl", "state/lock"}) {
            put(w.root / left, "");
            fs::permissions(w.root / left, fs::perms::none);
            bad("用不了", [] {});
            fs::remove_all(w.root / left);
        }
    }
    bad("history_minutes", [&] { w.config["venues"][1]["history_minutes"] = 300'000; });
    secret("uni.json", {{"private_key", "12"}});
    bad("uniswap_v3_arb", [] {});
    secret("uni.json", {{"private_key", key}});
    fs::permissions(w.root / "hl.json", fs::perms::group_read, fs::perm_options::add);
    bad("chmod 600", [] {});
    fs::permissions(w.root / "hl.json", fs::perms::group_read, fs::perm_options::remove);
    // 存盘坏了，启动会失败，检查也要说出来
    put(w.root / "state/loaded.json", "{坏");
    bad("loaded.json 读不懂", [] {});
    fs::remove(w.root / "state/loaded.json");
    put(w.root / "state/paper-7.json", "{坏");
    bad("账户 7 跑过模拟盘", [] {}); // 模拟的编号改成实盘，会动到真账户里的仓
    bad("paper-7.json 用不了", [&] {
        w.config["accounts"][0]["mode"] = "paper";
        w.config["accounts"][0].erase("gateway");
    });
    put(w.root / "state/state.json", "{}");
    bad("熔断存盘", [] {});
}

TEST(TraderConfig, MistakesAreRefused) {
    World w;
    const json good = w.config;
    auto bad = [&](const std::string& why, auto change) {
        w.config = good;
        change(w.config);
        throws_with(why, [&] { w.load(); });
    };
    bad("不认识这个字段", [](json& c) { c["admin_prot"] = 1; });
    bad("accounts[0].mode", [](json& c) { c["accounts"][0].erase("mode"); });
    bad("只能是 paper 或 live", [](json& c) { c["accounts"][0]["mode"] = "LIVE"; });
    bad("模拟账户不许配交易所凭证", [](json& c) { c["accounts"][0]["gateway"] = json::object(); });
    bad("accounts[0].gateway", [](json& c) { c["accounts"][0]["mode"] = "live"; });
    bad("accounts[0].day_loss", [](json& c) { c["accounts"][0]["day_loss"] = 0.03; });
    bad("accounts[0].day_loss", [](json& c) { c["accounts"][0]["day_loss"] = "0.123456789"; });
    bad("重复", [](json& c) { c["accounts"][1]["account_id"] = 101; });
    bad("场所没有配置", [](json& c) { c["accounts"][0]["venue"] = "hyperliquid"; });
    bad("写了两次", [](json& c) { c["venues"].push_back(c["venues"][0]); });
    bad("hyperliquid 没有品种 1", [](json& c) { c["venues"][0]["name"] = "hyperliquid"; });
    bad("venues[0].instruments", [](json& c) { c["venues"][0].erase("instruments"); });
    bad("至少要有一个品种", [](json& c) { c["venues"][0]["instruments"] = json::array(); });
    // 2^63+1：转成有符号数是负的，再截成 32 位就成了品种 1
    bad("没有品种 9223372036854775809",
        [](json& c) { c["venues"][0]["instruments"] = json::array({9223372036854775809ull}); });
    bad("品种 2 写了两次", [](json& c) { c["venues"][0]["instruments"] = {1, 2, 2}; });
    for (const json& id : {json(3), json(-1), json("1"), json(1.0), json(4'294'967'297)})
        bad("没有品种 " + id.dump(), [&](json& c) { c["venues"][0]["instruments"] = {1, id}; });
    bad("tick_ms", [](json& c) { c["tick_ms"] = 18446744073709551615ull; });
}

// refdata 里有研究用过的几十个品种，早就下架的也在。都交给网关的话，要么请求额度不够起不来，
// 要么因为查不到下架的那几个，不让实盘账户下单。
TEST(TraderConfig, TheGatewayOnlySeesTheInstrumentsWeTrade) {
    World w;
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    for (int id = 3; id <= 63; ++id) {
        ref["instruments"].push_back(ref["instruments"][0]);
        ref["instruments"].back()["id"] = id;
        ref["instruments"].back()["symbol"] = "GONE" + std::to_string(id) + "USDT";
    }
    put(w.root / "refdata.json", ref.dump());
    const Config c = w.load();
    const auto market = c.market_of(c.venues[0], kNoon);
    ASSERT_EQ(market.instruments.size(), 2u);
    EXPECT_EQ(market.instruments[0].id, 1u);
    EXPECT_EQ(market.instruments[1].id, 2u);
    EXPECT_NE(c.instrument(63), nullptr); // 编号还认得：滚动名单的策略会声明它
}

// 装上了也永远不会开口的策略，不能让它静静地占着账户。交易进程加载时走的是同一处检查。
TEST(TraderCheck, RefusesAStrategyThatCouldNeverSpeak) {
    World w;
    auto said = [&] { return check(w.load(), *w.now); };
    auto expect = [&](const std::string& want) {
        const std::string got = said();
        EXPECT_NE(got.find(want), std::string::npos) << want << "\n" << got;
    };
    // 种子策略要 168 根小时线
    w.strategy(3, 101, bytes_of(QUANT_SEED_WASM));
    w.config["history_minutes"] = 20'000;
    w.config["venues"][0]["history_minutes"] = 168 * 60 - 1; // 看的是它那个场所补多少
    expect("策略 3：不会加载。预热要 10080 分钟的历史，配置里 binance_um 的 history_minutes 只有 "
           "10079");
    w.config["venues"][0]["history_minutes"] = 168 * 60;
    expect("策略 3：账户 101，");

    // 品种没有写进配置，收不到行情
    w.config["venues"][0]["instruments"] = json::array({2});
    expect("策略 3：不会加载。配置里 binance_um 的 instruments 没有这些品种，收不到行情：1");
    w.strategy(3, 101, basket_strategy(1, 0.5, 2), {1, 2}); // 成员会变，还有一个能用
    expect("策略 3：账户 101，");
    // 没列出来的那个，走了的没关系；现在就在名单里的不行，回测里有它
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    auto until = [&](const json& end) {
        ref["instruments"][0]["members"] = json::array({json::array({0, end})});
        put(w.root / "refdata.json", ref.dump());
    };
    until(1);
    expect("策略 3：账户 101，");
    // 一直在的，和已经定了哪天下架、今天还在的
    for (const json& end : {json(), json(*w.now + kHourNs)}) {
        until(end);
        expect("策略 3：不会加载。这些品种现在就在名单里，配置里 binance_um 的 instruments "
               "却没有：1");
    }
    w.config["venues"][0]["instruments"] = {1, 2};
    w.strategy(3, 101, pair_strategy(), {1, 2});
    expect("策略 3：账户 101，");
}

// 除息和拆股在交易进程里还没接：表没人更新，拆股那天会拿着旧股数算新价格。所以先一律不加载。
TEST(TraderCheck, RefusesStockContracts) {
    World w;
    json ref = json::parse(read_all((w.root / "refdata.json").string()));
    ref["instruments"][0]["market"] = "EQUITY";
    put(w.root / "refdata.json", ref.dump());
    put(w.root / "corp_actions.json",
        json{{"through_ns", *w.now + kDay}, {"actions", json::array()}}.dump());
    w.strategy(3, 101, constant_strategy(0.5, 1), {1});
    w.strategy(4, 102, constant_strategy(0.5, 2), {2});
    const std::string got = check(w.load(), *w.now);
    EXPECT_NE(got.find("策略 3：不会加载。交易进程还不能跑股票合约：1 BTCUSDT"), std::string::npos)
        << got;
    EXPECT_NE(got.find("策略 4：账户 102，"), std::string::npos) << got; // 别的照常
}

// 手里还可能有仓位的账户，改完配置就接管不了、或者平不掉的，动手换版本之前就要拦住。
TEST(TraderCheck, RefusesToLetGoOfAnAccountThatMayHoldAPosition) {
    World w;
    w.go_live();
    w.strategy(3, 101, pair_strategy(), {1, 2}, true, kNoon + kDay);
    const AccountSpec spec{.strategy_id = 3,
                           .account_id = 101,
                           .capital = 10'000 * kMoneyOne,
                           .leverage_bp = 10'000,
                           .bar_minutes = 1,
                           .instruments = {1, 2}};
    put(w.root / "state/loaded.json", json::array({to_json(spec)}).dump());
    const json good = w.config;
    auto ok = [&] { EXPECT_NO_THROW(check(w.load(), *w.now)); };
    auto bad = [&](const std::string& why) { throws_with(why, [&] { check(w.load(), *w.now); }); };
    ok();

    // 漏写了一个品种：策略装不上，仓位也平不掉
    w.config["venues"][0]["instruments"] = {2};
    bad("instruments 里没有品种 1");
    w.remove_strategy(3); // 策略已经没了，要平的仓还在
    bad("instruments 里没有品种 1");
    // 同一个策略换了清单，不再要品种 1，手里的却还没平
    w.strategy(3, 101, constant_strategy(0.5, 2), {2}, true, kNoon + kDay);
    bad("instruments 里没有品种 1");
    // 成员会变的策略声明的是历次名单，里面本来就有没列出的，接着跑的不拦
    w.config["venues"][0]["instruments"] = {1};
    w.strategy(3, 101, basket_strategy(1, 0.5, 2), {1, 2}, true, kNoon + kDay);
    ok();

    // 整个账户删掉了，留着的是另一个
    w.config = good;
    w.config["accounts"].erase(0);
    bad("这台机器没有账户 101");
    fs::remove_all(w.root / "strategies/strategies.d");
    bad("这台机器没有账户 101"); // 策略目录读不了的时候也一样
}

// 实盘账户改成模拟：接管的是一个空的模拟账户，马上就「平完」下线，交易所里的真仓位没人管。
TEST(TraderProcess, AnAccountThatWasLiveCannotComeBackAsPaper) {
    World w;
    w.go_live();
    w.strategy(3, 101, constant_strategy(0.5), {1}, true, kNoon + kDay);
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return !w.fake->received().empty(); }));
    w.stop();
    w.config["accounts"][0]["mode"] = "paper";
    w.config["accounts"][0].erase("gateway");
    const std::string why = "账户 101 上次是实盘";
    throws_with(why, [&] { w.start(); });
    throws_with(why, [&] { check(w.load(), *w.now); }); // 拒绝的那次也没留下模拟盘的存盘
    put(w.root / "state/loaded.json", "[]");            // 平完下线以后可以改
    EXPECT_NO_THROW(check(w.load(), *w.now));
}

// 配置里不该有密钥，但总有人会写进去。语法错误的报错会进日志，不能把原文带出来。
TEST(TraderConfig, SyntaxErrorsNeverQuoteTheFile) {
    World w;
    const std::string path = (w.root / "broken.json").string();
    put(path, "{\n  \"accounts\": [\n    {\"api_secret\": \"TOPSECRET-VALUE\n\"}]}");
    try {
        load_config(path);
        ADD_FAILURE() << "应该报错";
    } catch (const std::exception& e) {
        const std::string what = e.what();
        EXPECT_EQ(what.find("TOPSECRET"), std::string::npos) << what;
        EXPECT_NE(what.find("第 3 行"), std::string::npos) << what;
    }
}

TEST(TraderProcess, RefusesASecondInstanceOnTheSameState) {
    World w;
    w.start();
    throws_with("已经有一个交易进程", [&] { Trader second(w.load(), w.clock()); });
}

TEST(TraderProcess, WrongGatewayStopsTheStart) {
    auto start = [](const char* gateway, json options) {
        World w;
        w.config["venues"][0]["gateway"] = gateway;
        w.config["venues"][0]["options"] = std::move(options);
        Trader t(w.load(), w.clock());
    };
    const json mainnet = {{"network", "mainnet"}};
    throws_with("不认识的网关种类", [&] { start("kraken", mainnet); });
    throws_with("不是给 binance_um 用的", [&] { start("hyperliquid", mainnet); });
    throws_with("network", [&] { start("binance", json::object()); }); // 接哪个网必须写明
    EXPECT_NO_THROW(start("binance", mainnet));                        // 只构造，没有启动，不连网
}

TEST(TraderProcess, DamagedStateStopsTheStart) {
    World w;
    put(w.root / "state/state.json", "{\"start_sec\": 1");
    EXPECT_THROW(w.start(), std::exception); // 不能当成「没有熔断」接着跑
    put(w.root / "state/state.json", "{}");
    EXPECT_THROW(w.start(), std::exception);
}

TEST(TraderDeathTest, FullQueueEndsTheProcess) {
    auto overflow = [] {
        Queue<int, 4> q("io→core");
        for (int i = 0; i < 100; ++i)
            q.push(i);
    };
    EXPECT_EXIT(overflow(), ::testing::ExitedWithCode(3), "队列满了");
    Queue<int, 4> q("io→recorder"); // 录制的那条只丢弃、计数
    for (int i = 0; i < 100; ++i)
        q.try_push(i);
    EXPECT_EQ(q.depth() + q.dropped(), 100u);
    EXPECT_GT(q.dropped(), 0u);
}

// 断线补跑时策略线程一口气给出几万个目标。对方慢，就等它，一条不少；对方已经停了，就放弃。
TEST(TraderQueue, ABurstWaitsForTheConsumer) {
    Queue<int, 8> q("strategy→core");
    std::atomic<bool> stop{false}, filled{false};
    std::thread producer([&] {
        for (int i = 0; i < 1'000; ++i)
            EXPECT_TRUE(q.push_waiting(i, stop));
        filled = true;
        while (q.push_waiting(-1, stop)) {
        }
    });
    World::wait_until([&] { return q.depth() == 5; }, "生产方停下来等");
    for (int i = 0, got = 0; i < 1'000; ++i) {
        World::wait_until([&] { return q.try_pop(got); }, "下一条");
        ASSERT_EQ(got, i);
    }
    World::wait_until([&] { return filled && q.depth() == 5; }, "又停下来等");
    stop = true;
    producer.join();
}

// ---- 存盘 ----

TEST(TraderState, RoundTrip) {
    World w;
    const std::string path = (w.root / "s.json").string();
    EXPECT_TRUE(load_state(path).accounts.empty());
    SavedState s;
    s.start_sec = 1'800'000'000;
    s.circuits[{AdminCmd::Scope::Strategy, 3}] = {.scope = risk::Scope::Strategy,
                                                  .state = risk::CircuitState::Halted,
                                                  .reason = risk::Reason::Drawdown,
                                                  .value = -5,
                                                  .limit = INT64_MAX,
                                                  .instrument_id = 2};
    s.accounts[101] = {.strategy_id = 3,
                       .marks = {.day = 20'000, .day_start = 7, .peak = INT64_MAX},
                       .fees = -1,
                       .funding = 2,
                       .gas = 3};
    s.disabled = {4, 5};
    s.leftovers[101] = {{1, 1}, {2, INT64_MIN}};
    save_state(path, s);
    const SavedState back = load_state(path);
    EXPECT_EQ(to_json(back), to_json(s));
    EXPECT_EQ(back.accounts, s.accounts);
    EXPECT_EQ(back.leftovers, s.leftovers);
    // 以前的存盘没有 gas 这一项。当 0，不能当成坏文件拒绝启动
    json old = to_json(s);
    old["accounts"]["101"].erase("gas");
    s.accounts[101].gas = 0;
    EXPECT_EQ(state_from_json(old).accounts, s.accounts);
}

// ---- 重放能不能发现不一致 ----

TEST(TraderReplay, NoticesEveryKindOfMismatch) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    w.start();
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }));
    w.advance(kMinuteNs);
    w.stop();
    const std::string rec = w.core_logs().at(0);
    const fs::path out = fs::path(rec).replace_extension(".out");
    const std::string good = read_all(out.string());
    auto replay = [&] { return replay_core(w.load(), rec, build_hash()); };
    ASSERT_FALSE(replay().first_diff);

    std::string changed = good;
    changed.replace(changed.find("qty="), 5, "qty=9");
    put(out, changed);
    EXPECT_TRUE(replay().first_diff);
    put(out, good + "cmd t=1\n"); // 当时多出一条
    EXPECT_TRUE(replay().first_diff);

    // 正常退出的，少一行都不行
    ASSERT_TRUE(good.ends_with("\nend\n"));
    const std::string lines = good.substr(0, good.size() - 4);
    const auto last = lines.rfind('\n', lines.size() - 2) + 1;
    put(out, "");
    EXPECT_TRUE(replay().first_diff);
    put(out, lines.substr(0, last) + "end\n");
    EXPECT_TRUE(replay().first_diff);
    // 被杀的没有 end。每个 Tick 都写一次盘，后面还有别的消息，说明那时已经写进去了：少了也不行
    put(out, lines);
    EXPECT_FALSE(replay().first_diff);
    put(out, lines.substr(0, last));
    EXPECT_TRUE(replay().first_diff);
    // 正好死在写出最后一条命令的那个 Tick 上，那一行只写了一半：说得通，报少了一行
    const std::string whole = read_all(rec);
    long long sent = 0;
    ASSERT_EQ(std::sscanf(lines.c_str() + last, "cmd t=%lld", &sent), 1);
    std::size_t end = 0;
    {
        RecReader r(rec);
        while (auto m = r.next())
            if (auto* t = std::get_if<Tick>(&*m); t && t->now_ns == sent) {
                end = r.offset();
                break;
            }
        ASSERT_GT(end, 0u);
        ASSERT_LT(end, r.size());
    }
    fs::resize_file(rec, end);
    put(out, lines.substr(0, last + 5));
    EXPECT_FALSE(replay().first_diff);
    EXPECT_EQ(replay().missing_lines, 1u);
    put(out, lines.substr(0, last) + "end\n"); // 说自己写完了，却少一行
    EXPECT_TRUE(replay().first_diff);
    put(rec, whole);
    put(out, good);

    throws_with("另一个构建", [&] { replay_core(w.load(), rec, std::string(64, 'a')); });
    w.config["accounts"][0]["rebalance_bp"] = 77;
    throws_with("配置", [&] { replay(); });
}

// ---- 模拟盘 ----

namespace {

// 里面那个网关：投递的函数当场就跑，行情由测试直接塞。
struct StubGateway final : venues::Gateway {
    venues::EventSink** sink;
    std::vector<GatewayCmd>* got;
    StubGateway(venues::EventSink** s, std::vector<GatewayCmd>* g) : sink(s), got(g) {}
    Venue venue() const override { return Venue::BinanceUm; }
    void start(venues::EventSink& s) override { *sink = &s; }
    void stop() override {}
    void send(const GatewayCmd& c) override { got->push_back(c); }
    void post(std::function<void()> fn) override { fn(); }
    std::int64_t heartbeat_ns() const override { return 0; }
    void write_metrics(std::string&) const override {}
};

Instrument perp() {
    Instrument i;
    i.id = 1;
    i.venue = "binance_um";
    i.symbol = "BTCUSDT";
    i.kind = Kind::Perp;
    i.price_exp = 2;
    i.qty_exp = 3;
    i.tick = 10; // 0.10
    i.lot = 1;   // 0.001
    i.min_notional = 50 * kMoneyOne;
    i.maker_fee = 20'000; // 0.02%
    i.taker_fee = 50'000; // 0.05%
    i.slippage = 20'000;  // 0.02%
    return i;
}

struct Paper : ::testing::Test, venues::EventSink {
    fs::path dir = fs::temp_directory_path() /
                   ("quant_paper_" + std::to_string(::getpid()) + "_" +
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::int64_t now = kNoon;
    std::int64_t skew = 0; // 交易所的钟比本机快多少
    std::vector<Msg> events;
    std::vector<GatewayCmd> inner;
    Events told;
    venues::EventSink* feed = nullptr;
    std::unique_ptr<PaperGateway> gw;

    void SetUp() override {
        fs::remove_all(dir);
        fs::create_directories(dir);
        open();
    }
    void TearDown() override { fs::remove_all(dir); }
    void open(std::vector<Instrument> instruments = {perp()}) {
        gw.reset();
        gw = std::make_unique<PaperGateway>(
            std::make_unique<StubGateway>(&feed, &inner), std::move(instruments),
            std::map<std::uint32_t, std::uint32_t>{{101, 0}}, std::set<std::uint32_t>{7},
            dir.string(), [this] { return now; }, told);
        gw->start(*this);
        gw->assign(101, 3, 10'000 * kMoneyOne); // 每次启动都会说一遍，同一个策略接着用
        told.take();
    }
    void on_event(const Msg& m) override { events.push_back(m); }

    void quote(std::int64_t bid, std::int64_t ask) {
        feed->on_event(
            Bbo{.exch_ts = now + skew, .recv_ts = now, .instrument_id = 1, .bid = bid, .ask = ask});
    }
    void funding(std::int64_t at, bool settled, std::int64_t mark) {
        Funding f;
        f.exch_ts = now + skew;
        f.recv_ts = now;
        f.next_ns = at;
        f.instrument_id = 1;
        f.settled = settled ? 1 : 0;
        f.rate = 10'000;
        f.mark = mark;
        feed->on_event(f);
    }
    void send(GatewayCmd::Kind kind, OrderRequest o, std::uint32_t account = 101) {
        gw->send({.sent_ns = now, .kind = kind, .account_id = account, .order = o});
    }
    static OrderRequest order(std::uint64_t id, Side side, OrderKind kind, std::int64_t price,
                              std::int64_t qty, bool reduce_only = false) {
        OrderRequest o;
        o.cl_id = id;
        o.instrument_id = 1;
        o.side = side;
        o.kind = kind;
        o.price = price;
        o.qty = qty;
        o.reduce_only = reduce_only;
        return o;
    }
    std::vector<ExecReport> reports() {
        std::vector<ExecReport> out;
        for (const auto& m : std::exchange(events, {}))
            if (auto* e = std::get_if<Exec>(&m))
                out.push_back(e->report);
        return out;
    }
    json saved() const { return json::parse(read_all((dir / "paper-101.json").string())); }
};

} // namespace

TEST_F(Paper, TakerPaysTheOtherSidePlusSlippage) {
    quote(5'000'000, 5'000'010); // 50000.0 / 50000.1
    events.clear();
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100)); // 0.1 个
    const auto r = reports();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].status, OrderStatus::New);
    EXPECT_EQ(r[1].status, OrderStatus::Filled);
    // 手算：50000.1 × 1.0002 = 50010.10002，往上取到 0.1 是 50010.2；
    // 手续费 5001.02 × 0.05% = 2.50051
    EXPECT_EQ(r[1].fill_price, 5'001'020);
    EXPECT_EQ(r[1].fill_qty, 100);
    EXPECT_EQ(r[1].fee, 250'051'000);
    EXPECT_FALSE(r[1].is_maker);
    EXPECT_EQ(saved()["positions"][0]["position"], 100);

    send(GatewayCmd::Kind::New, order(2, Side::Buy, OrderKind::Ioc, 5'001'010, 100));
    EXPECT_EQ(reports().back().status, OrderStatus::Canceled); // 滑点后比保护价差，不成交
}

TEST_F(Paper, RestingOrderMustBeCrossedNotTouched) {
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::PostOnly, 5'000'000, 100));
    events.clear();
    quote(4'999'990, 5'000'000); // 卖一刚好碰到
    EXPECT_TRUE(reports().empty());
    quote(4'999'980, 4'999'990); // 越过
    const auto r = reports();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].fill_price, 5'000'000);
    EXPECT_TRUE(r[0].is_maker);
    EXPECT_EQ(r[0].fee, 100'000'000); // 5000 × 0.02% = 1
    // 会立刻成交的挂单，拒绝
    send(GatewayCmd::Kind::New, order(2, Side::Buy, OrderKind::PostOnly, 4'999'990, 100));
    EXPECT_EQ(reports().back().reason, RejectReason::WouldCross);
}

TEST_F(Paper, ReduceOnlyNeverAddsOrFlips) {
    quote(5'000'000, 5'000'010);
    auto status = [&](std::uint64_t id, Side side, std::int64_t qty) {
        send(GatewayCmd::Kind::New,
             order(id, side, OrderKind::Ioc, side == Side::Buy ? 5'050'000 : 4'950'000, qty, true));
        return reports().back().status;
    };
    EXPECT_EQ(status(1, Side::Sell, 100), OrderStatus::Rejected); // 空仓
    send(GatewayCmd::Kind::New, order(2, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    EXPECT_EQ(status(3, Side::Buy, 10), OrderStatus::Rejected);
    EXPECT_EQ(status(4, Side::Sell, 101), OrderStatus::Rejected);
    EXPECT_EQ(status(5, Side::Sell, 100), OrderStatus::Filled);
    EXPECT_EQ(status(5, Side::Sell, 100), OrderStatus::Rejected); // 单号用过了
}

TEST_F(Paper, QueryAndCancelAll) {
    quote(5'000'000, 5'000'010);
    for (std::uint64_t id : {1u, 2u})
        send(GatewayCmd::Kind::New, order(id, Side::Buy, OrderKind::PostOnly, 4'900'000, 100));
    send(GatewayCmd::Kind::New, order(3, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    events.clear();
    send(GatewayCmd::Kind::Query, order(1, Side::Buy, OrderKind::PostOnly, 0, 0));
    EXPECT_EQ(reports().at(0).status, OrderStatus::New);
    send(GatewayCmd::Kind::Query, order(3, Side::Buy, OrderKind::Ioc, 0, 0));
    const auto done = reports().at(0);
    EXPECT_EQ(done.status, OrderStatus::Filled);
    EXPECT_EQ(done.fill_qty, 0); // 成交已经报过，不能再算一遍
    send(GatewayCmd::Kind::Query, order(9, Side::Buy, OrderKind::Ioc, 0, 0));
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(std::get<NotFound>(events[0]).cl_id, 9u);
    events.clear();
    send(GatewayCmd::Kind::CancelAll, {});
    const auto r = reports();
    ASSERT_EQ(r.size(), 2u);
    for (const auto& x : r)
        EXPECT_EQ(x.status, OrderStatus::Canceled);
}

TEST_F(Paper, FundingUsesThePositionAtSettlement) {
    const std::int64_t at = kNoon + 4 * kHourNs;
    funding(at, false, 5'000'000);
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    now = at + kSecondNs;
    // 刚过结算时刻就平掉了，结算消息两分钟后才来：这一期仍然要付
    send(GatewayCmd::Kind::New, order(2, Side::Sell, OrderKind::Ioc, 4'950'000, 100, true));
    const Money before = saved()["cash"];
    now = at + 2 * kMinuteNs;
    funding(at + 40'000'000, true, 5'000'000); // 实际结算晚了 40 毫秒
    // 0.1 个 × 50000 × 0.01% = 0.5
    EXPECT_EQ(saved()["cash"].get<Money>(), before - 50'000'000);
    funding(at + 40'000'000, true, 5'000'000); // 重发的不能再扣
    open();                                    // 重启后又收到一遍，也不能再扣
    funding(at + 40'000'000, true, 5'000'000);
    EXPECT_EQ(saved()["cash"].get<Money>(), before - 50'000'000);
    EXPECT_EQ(saved()["funding"], 50'000'000);
}

// 本机的钟比交易所慢：到点后的第一条消息已经在说再下一次了，而本机以为还没到。
TEST_F(Paper, FundingIsNotMissedWhenOurClockIsSlow) {
    for (const std::int64_t slow : {kSecondNs / 30, 2 * kSecondNs}) {
        fs::remove(dir / "paper-101.json");
        now = kNoon;
        open();
        skew = slow;
        const std::int64_t at = kNoon + 4 * kHourNs;
        funding(at, false, 5'000'000);
        quote(5'000'000, 5'000'010);
        send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
        now = at - slow; // 交易所正好到点
        funding(at + 8 * kHourNs, false, 5'000'000);
        now = at + 50 * kSecondNs;
        send(GatewayCmd::Kind::New, order(2, Side::Sell, OrderKind::Ioc, 4'950'000, 100, true));
        const Money before = saved()["cash"];
        now = at + 2 * kMinuteNs;
        funding(at, true, 5'000'000);
        EXPECT_EQ(saved()["cash"].get<Money>(), before - 50'000'000) << slow; // 0.5
        EXPECT_EQ(saved()["settlements"][0]["next_ns"], at + 8 * kHourNs) << slow;

        // 交易所到点以后、下一条资金费消息之前成交的，不算进这一次。预测值晚一步才换成下一次的也一样
        const std::int64_t next = at + 8 * kHourNs;
        now = next - slow;
        quote(5'000'000, 5'000'010);
        send(GatewayCmd::Kind::New, order(3, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
        funding(next, false, 5'000'000);
        quote(5'000'000, 5'000'010);
        const Money held_none = saved()["cash"];
        now = next + kMinuteNs;
        funding(next, true, 5'000'000);
        EXPECT_EQ(saved()["cash"].get<Money>(), held_none) << slow;
    }
}

// 进程停着的时候跨过了结算。
TEST_F(Paper, ASettlementDuringARestartIsNotForgotten) {
    const std::int64_t at = kNoon + 4 * kHourNs;
    funding(at, false, 5'000'000);
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    now = at + 30 * kSecondNs;
    open();
    // 起来以后又加了仓，结算消息才来：按结算那一刻的持仓算
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(2, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    const Money before = saved()["cash"];
    open(); // 记下来的持仓也要扛得住再重启一次
    funding(at, true, 5'000'000);
    EXPECT_EQ(saved()["cash"].get<Money>(), before - 50'000'000);
    funding(at + 8 * kHourNs, false, 5'000'000); // 之后再没有成交，靠它自己存盘
    now += kHourNs;
    quote(5'000'000, 5'000'010);
    EXPECT_TRUE(told.take().empty());

    // 一直没有来：不猜费率，但要说出来，只说一次
    now = at + 8 * kHourNs + kSecondNs;
    open();
    for (int i = 0; i < 30; ++i, now += kMinuteNs)
        quote(5'000'000, 5'000'010);
    EXPECT_EQ(saved()["cash"].get<Money>(), before - 50'000'000);
    const auto e = told.take();
    ASSERT_EQ(e.size(), 1u);
    EXPECT_EQ(e[0].kind, "funding_missed");
    EXPECT_EQ(e[0].scope, "account:101");
    EXPECT_EQ(e[0].detail["due_ns"], at + 8 * kHourNs);
    EXPECT_EQ(e[0].detail["position"], 200);
}

TEST_F(Paper, RestartKeepsTheMoneyAndWaitsForAPrice) {
    funding(kNoon + kHourNs, false, 5'000'000);
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    events.clear();
    auto snapshot = [&](std::uint64_t id) {
        events.clear();
        send(GatewayCmd::Kind::Snapshot, order(id, Side::Buy, OrderKind::Ioc, 0, 0));
        return events;
    };
    const auto before = snapshot(11);
    ASSERT_EQ(before.size(), 2u);
    EXPECT_EQ(std::get<AccountState>(before[0]).snapshot_id, 11);
    EXPECT_EQ(std::get<AccountState>(before[0]).n_positions, 1u);
    EXPECT_EQ(std::get<PositionState>(before[1]).position, 100);

    open();
    EXPECT_TRUE(snapshot(12).empty()); // 还没有价格，权益算不出来，不回答
    funding(kNoon + kHourNs, false, 5'000'000);
    const auto after = snapshot(13);
    ASSERT_EQ(after.size(), 2u);
    EXPECT_EQ(std::get<AccountState>(after[0]).equity, std::get<AccountState>(before[0]).equity);

    put(dir / "paper-101.json", "{}");
    throws_with("用不了", [&] { open(); });
    put(dir / "paper-101.json", saved().dump().substr(0, 1));
    throws_with("用不了", [&] { open(); }); // 不能当成新账户重新发钱
}

// 账户换了策略：没有持仓就从新的资金重新开始，前一个的手续费、还没结的资金费都不带过来。
TEST_F(Paper, ANewStrategyStartsWithItsOwnCapital) {
    const std::int64_t at = kNoon + 4 * kHourNs;
    funding(at, false, 5'000'000);
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    now = at + kSecondNs; // 刚过结算时刻就平掉，结果还没来
    send(GatewayCmd::Kind::New, order(2, Side::Sell, OrderKind::Ioc, 4'950'000, 100, true));
    const json before = saved();
    EXPECT_LT(before["cash"].get<Money>(), 10'000 * kMoneyOne);
    gw->assign(101, 3, 5'000 * kMoneyOne); // 还是它，不动
    EXPECT_EQ(saved(), before);
    EXPECT_TRUE(told.take().empty());

    gw->assign(101, 4, 5'000 * kMoneyOne);
    const auto e = told.take();
    ASSERT_EQ(e.size(), 1u);
    EXPECT_EQ(e[0].kind, "paper_reset");
    EXPECT_EQ(e[0].scope, "account:101");
    EXPECT_EQ(e[0].detail["from_strategy"], 3);
    EXPECT_EQ(e[0].detail["to_strategy"], 4);
    EXPECT_EQ(e[0].detail["cash"], before["cash"]);
    now = at + 2 * kMinuteNs;
    funding(at, true, 5'000'000); // 上一个策略那时候的持仓，不能让新来的付
    EXPECT_EQ(saved()["cash"], 5'000 * kMoneyOne);
    EXPECT_EQ(saved()["fees"], 0);
    EXPECT_EQ(saved()["funding"], 0);

    // 还有零头：平不掉，也不能凭空抹掉。钱不动，但要说出来还有多少
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(3, Side::Buy, OrderKind::Ioc, 5'050'000, 1));
    const json dust = saved();
    gw->assign(101, 5, 10'000 * kMoneyOne);
    const auto kept = told.take();
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0].kind, "paper_not_reset");
    EXPECT_EQ(kept[0].detail["cash"], dust["cash"]);
    EXPECT_EQ(saved()["cash"], dust["cash"]);
    EXPECT_EQ(saved()["positions"], dust["positions"]);
    EXPECT_EQ(saved()["strategy_id"], 5); // 只说一次
}

// 启动时补的历史费率要照样往外给，但不能拿来记账：那几次结算早就过去了。
TEST_F(Paper, PastFundingNeverTouchesTheMoney) {
    const std::int64_t at = kNoon + 4 * kHourNs;
    funding(at, false, 5'000'000);
    quote(5'000'000, 5'000'010);
    send(GatewayCmd::Kind::New, order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100));
    now = at + kMinuteNs; // 停着的时候跨过了结算
    open();
    const json before = saved();
    events.clear();
    for (const std::int64_t past : {at - 8 * kHourNs, at})
        feed->on_event(Funding{.exch_ts = past,
                               .recv_ts = now,
                               .instrument_id = 1,
                               .settled = 2,
                               .mark = 5'000'000,
                               .rate = 10'000,
                               .next_ns = past});
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(saved(), before);
    funding(at, true, 5'000'000); // 真的结算消息来了，照样记
    EXPECT_EQ(saved()["cash"].get<Money>(), before["cash"].get<Money>() - 50'000'000);
}

// 只有名单里的实盘账户，命令才会往里传。
TEST_F(Paper, OnlyListedLiveAccountsReachTheVenue) {
    const auto o = order(1, Side::Buy, OrderKind::Ioc, 5'050'000, 100);
    send(GatewayCmd::Kind::New, o, 101);
    EXPECT_TRUE(inner.empty());
    EXPECT_THROW(send(GatewayCmd::Kind::New, o, 8), std::invalid_argument);
    EXPECT_TRUE(inner.empty());
    send(GatewayCmd::Kind::New, o, 7);
    EXPECT_EQ(inner.size(), 1u);
    EXPECT_THROW(PaperGateway(
                     std::make_unique<StubGateway>(&feed, &inner), {perp()}, {{7, 0}}, {7},
                     dir.string(), [] { return kNoon; }, told),
                 std::invalid_argument); // 同一个账户不能既是模拟又是实盘
}

// ---- 策略线程 ----

// 网关保证每个品种的线严格递增。没做到的那根不能给策略，还要说出来。
TEST(TraderStrategies, BarsOutOfOrderAreRefusedAndReported) {
    World w;
    w.strategy(3, 101, constant_strategy(0.5));
    const Config c = w.load();
    Events events;
    {
        std::vector<Msg> sent;
        Strategies s(
            c, *w.now, events, {},
            [&](const FromStrategy& m) {
                delete m.spec;
                sent.push_back(m.msg);
            },
            [] {});
        const Instrument& i = c.refdata.at(0);
        auto feed = [&](std::int64_t open) {
            s.on_market({.msg = FakeGateway::bar(i, open), .mono_ns = 0}, *w.now);
            s.step(*w.now);
        };
        while (s.step(*w.now)) { // 等模块试编完、装上
        }
        for (std::int64_t t = kNoon - 5 * kMinuteNs; t < kNoon; t += kMinuteNs)
            feed(t);
        *w.now = kNoon + kMinuteNs;
        feed(kNoon);
        EXPECT_TRUE(std::ranges::none_of(
            events.take(), [](const Event& e) { return e.kind != "strategy_loaded"; }));
        feed(kNoon);                 // 重复
        feed(kNoon - 2 * kMinuteNs); // 倒退
        const auto told = events.take();
        ASSERT_EQ(told.size(), 2u);
        EXPECT_EQ(told[0].kind, "bar_out_of_order");
        EXPECT_EQ(told[1].kind, "bar_out_of_order");
        EXPECT_EQ(std::ranges::count_if(
                      sent, [](const Msg& m) { return std::holds_alternative<TargetWeight>(m); }),
                  1);
    }
    const auto calls = w.calls();
    ASSERT_EQ(calls.size(), 6u);
    for (std::size_t k = 1; k < calls.size(); ++k)
        EXPECT_EQ(calls[k].head.now_ns, calls[k - 1].head.now_ns + kMinuteNs);
}

namespace {

using Legs = std::map<std::uint32_t, double>;

// 只有策略线程，线一根根地喂。策略 3 在两个品种上平分 0.5；品种 2 的成员段是 members，null 是不写。
struct Listing {
    explicit Listing(const json& members) {
        if (!members.is_null()) {
            json ref = json::parse(read_all((w.root / "refdata.json").string()));
            ref["instruments"][1]["members"] = members;
            put(w.root / "refdata.json", ref.dump());
        }
        w.strategy(3, 101, share_strategy(2, 0.5), {1, 2});
        c = w.load();
        s = std::make_unique<Strategies>(
            c, *w.now, events, std::set<std::uint32_t>{},
            [this](const FromStrategy& m) {
                delete m.spec;
                if (auto* t = std::get_if<TargetWeight>(&m.msg))
                    sent[t->bar_close_ns][t->instrument_id] = t->weight;
            },
            [] {});
        drain(); // 装上
    }
    void drain() {
        while (s->step(*w.now)) {
        }
    }
    void feed(std::uint32_t id, std::int64_t open, bool backfill = false) {
        Kline k = FakeGateway::bar(c.refdata.at(id - 1), open);
        k.backfill = backfill ? 1 : 0;
        s->on_market({.msg = k, .mono_ns = 0}, *w.now);
    }
    void hold(double weight) {
        s->on_core(StrategyView{.strategy_id = 3, .instrument_id = 2, .position_weight = weight});
    }

    World w;
    Config c;
    Events events;
    std::map<std::int64_t, Legs> sent; // 收盘时刻 → 品种 → 目标
    std::unique_ptr<Strategies> s;
};

} // namespace

// 离开名单的品种要给一个
// 0，可是没有行情的不能给：核心线程等不到它的价格，别的品种的目标也跟着作废。
// 等它有了行情，仓位又还在，再补上。
TEST(TraderStrategies, ALeaverWithoutPricesDoesNotHoldUpTheOthers) {
    const std::int64_t leaves = kNoon + 3 * kMinuteNs;
    Listing l(json::array({json::array({0, leaves})}));
    auto& [w, c, events, sent, s] = l;
    auto drain = [&] { l.drain(); };
    auto feed = [&](std::uint32_t id, std::int64_t open) { l.feed(id, open); };
    *w.now = leaves - kMinuteNs + kSecondNs; // 品种 2 的历史等了两分钟也没来，不等了
    for (std::int64_t t = kNoon - 5 * kMinuteNs; t < leaves - kMinuteNs; t += kMinuteNs)
        feed(1, t);
    drain();
    EXPECT_TRUE(sent.empty());

    l.hold(0.1);
    *w.now = leaves;
    feed(1, leaves - kMinuteNs);
    *w.now += c.bar_wait_ns;
    drain();
    EXPECT_EQ(sent.at(leaves), (Legs{{1, 0.5}}));

    *w.now = leaves + kMinuteNs;
    feed(2, leaves);
    feed(1, leaves);
    drain();
    EXPECT_EQ(sent.at(leaves + kMinuteNs), (Legs{{1, 0.5}, {2, 0.0}}));

    // 走了的不等它。它的线晚到，本来就不给策略看，不用报
    *w.now += kMinuteNs;
    feed(1, leaves + kMinuteNs);
    drain();
    EXPECT_TRUE(sent.contains(leaves + 2 * kMinuteNs));
    events.take();
    feed(2, leaves + kMinuteNs);
    EXPECT_TRUE(events.take().empty());
}

// 停机期间下架的：交易所的历史接口可能照样给平线，盘口却再也没有。只有补来的线，不算有行情。
TEST(TraderStrategies, BackfilledBarsAreNotProofOfAPrice) {
    Listing l(json::array({json::array({0, kNoon - 2 * kMinuteNs})}));
    l.hold(0.1);
    for (std::int64_t t = kNoon - 5 * kMinuteNs; t < kNoon; t += kMinuteNs)
        for (std::uint32_t id : {1, 2})
            l.feed(id, t, true);
    l.drain(); // 预热完
    *l.w.now = kNoon + kMinuteNs;
    l.feed(2, kNoon, true);
    l.feed(1, kNoon);
    l.drain();
    EXPECT_EQ(l.sent.at(kNoon + kMinuteNs), (Legs{{1, 0.5}}));

    *l.w.now += kMinuteNs;
    l.feed(2, kNoon + kMinuteNs); // 实时的来了
    l.feed(1, kNoon + kMinuteNs);
    l.drain();
    EXPECT_EQ(l.sent.at(kNoon + 2 * kMinuteNs), (Legs{{1, 0.5}, {2, 0.0}}));
}

// 已经下架、名单还没重写的：策略归零时照样带上它。没有仓位的 0 不用发，发了整组都等不到价格。
TEST(TraderStrategies, AnIdleZeroIsNotSentForAMemberWithoutAPrice) {
    auto zero_sent = [](const json& members, double held) {
        Listing l(members);
        l.hold(held);
        *l.w.now = kNoon + 2 * kMinuteNs + kSecondNs; // 品种 2 一根线都没有，等够两分钟
        for (std::int64_t t = kNoon - 5 * kMinuteNs; t < kNoon + 2 * kMinuteNs; t += kMinuteNs)
            l.feed(1, t);
        l.drain();
        *l.w.now = kNoon + 3 * kMinuteNs;
        l.feed(1, kNoon + 2 * kMinuteNs);
        *l.w.now += l.c.bar_wait_ns;
        l.drain();
        const Legs legs = l.sent.at(kNoon + 3 * kMinuteNs);
        EXPECT_EQ(legs.at(1), 0.5);
        return legs.contains(2);
    };
    const json open = json::array({json::array({0, nullptr})});
    EXPECT_FALSE(zero_sent(open, 0));
    EXPECT_TRUE(zero_sent(open, 0.1));  // 有仓位的是真要平，不能悄悄去掉
    EXPECT_TRUE(zero_sent(nullptr, 0)); // 没写成员段的，和以前一样
}

// 没有签名的模块要限时，有签名的不限：限时看的是钟，机器顿一下不该停掉一个实盘策略。
TEST(TraderStrategies, OnlyUnsignedModulesAreTimed) {
    EXPECT_GT(limits_for(0).wall_ms, 0u);
    EXPECT_LE(limits_for(0).wall_ms, 500u);
    EXPECT_EQ(limits_for(kNoon).wall_ms, 0u);
}

// 新的一根线来了：有签名的先算，没有签名的一轮只算一个。它们一次调用能占半秒，几个排在前面的话，
// 实盘就不止晚半秒了。
TEST(TraderStrategies, SignedStrategiesGoFirstAndUnsignedOnesTakeTurns) {
    World w;
    w.go_live(1);
    w.config["accounts"].push_back(
        {{"account_id", 103}, {"venue", "binance_um"}, {"mode", "paper"}});
    w.strategy(3, 101, constant_strategy(0.1));
    w.strategy(4, 103, constant_strategy(0.1));
    w.strategy(5, 102, constant_strategy(0.1), {1}, true, kNoon + kDay);
    const Config c = w.load();
    Events events;
    std::vector<std::uint32_t> sent; // 每个目标是哪个策略给的
    Strategies s(
        c, *w.now, events, {},
        [&](const FromStrategy& m) {
            delete m.spec;
            if (auto* t = std::get_if<TargetWeight>(&m.msg))
                sent.push_back(t->strategy_id);
        },
        [] {});
    auto drain = [&] {
        while (s.step(*w.now)) {
        }
    };
    drain(); // 装上
    auto feed = [&](std::int64_t open) {
        s.on_market({.msg = FakeGateway::bar(c.refdata.at(0), open), .mono_ns = 0}, *w.now);
    };
    feed(kNoon - kMinuteNs);
    drain(); // 预热
    EXPECT_TRUE(sent.empty());
    for (int k = 0; k < 2; ++k) {
        *w.now += kMinuteNs;
        feed(*w.now - kMinuteNs);
        sent.clear();
        s.step(*w.now);
        EXPECT_EQ(sent, std::vector<std::uint32_t>{5});
        s.step(*w.now);
        ASSERT_EQ(sent.size(), 2u);
        s.step(*w.now);
        ASSERT_EQ(sent.size(), 3u);
        EXPECT_EQ(sent[1] + sent[2], 7u); // 3 和 4 各一次
    }
}

// 一个每次调用都把指令数额度快用满的模块，预热要跑很久。别的策略不能等它跑完。
TEST(TraderStrategies, ASlowWarmUpDoesNotStarveTheOthers) {
    World w;
    w.strategy(3, 101, slow_to_run_strategy(0.5));
    w.strategy(4, 102, constant_strategy(0.25));
    const Config c = w.load();
    Events events;
    std::vector<std::uint32_t> sent; // 每个目标是哪个策略给的
    Strategies s(
        c, *w.now, events, {},
        [&](const FromStrategy& m) {
            delete m.spec;
            if (auto* t = std::get_if<TargetWeight>(&m.msg))
                sent.push_back(t->strategy_id);
        },
        [] {});
    while (s.step(*w.now)) {
    }
    const Instrument& i = c.refdata.at(0);
    for (std::int64_t t = kNoon - 60 * kMinuteNs; t < kNoon; t += kMinuteNs)
        s.on_market({.msg = FakeGateway::bar(i, t), .mono_ns = 0}, *w.now);
    for (int k = 0; k < 2; ++k)
        s.step(*w.now); // 各轮到一次，都开始预热。慢的那个还没跑完
    *w.now = kNoon + kMinuteNs;
    s.on_market({.msg = FakeGateway::bar(i, kNoon), .mono_ns = 0}, *w.now);
    for (int k = 0; k < 2; ++k)
        s.step(*w.now);
    EXPECT_EQ(sent, std::vector<std::uint32_t>{4});
    while (s.step(*w.now)) {
    }
    EXPECT_EQ(sent, (std::vector<std::uint32_t>{4, 3})); // 慢的那个最后也跑完了，一根不少
    EXPECT_TRUE(std::ranges::none_of(events.take(),
                                     [](const Event& e) { return e.kind != "strategy_loaded"; }));
}

// ---- 试编 ----

TEST(TraderTrial, PassesGoodModulesAndNamesBadOnes) {
    const auto good = constant_strategy(0.5);
    EXPECT_EQ(TrialCompile(QUANT_TRADER, good).wait(), "");
    EXPECT_EQ(TrialCompile(QUANT_TRADER, bytes_of(QUANT_SEED_WASM)).wait(), "");
    const std::vector<std::uint8_t> junk{'n', 'o', 't', ' ', 'w', 'a', 's', 'm'};
    EXPECT_NE(TrialCompile(QUANT_TRADER, junk).wait().find("不是合法的 wasm"), std::string::npos);
    EXPECT_NE(TrialCompile(QUANT_TRADER, {}).wait(), "");
    EXPECT_THROW(TrialCompile("/no/such/trader", good), std::system_error);
}

// 退出的时候正好在试编：杀掉它，不等。
TEST(TraderTrial, AnUnfinishedTrialIsKilled) {
    World w;
    const fs::path stuck = w.root / "stuck";
    put(stuck, "#!/bin/sh\necho $$ > '" + (w.root / "pid").string() + "'\nexec sleep 1000\n");
    fs::permissions(stuck, fs::perms::owner_all);
    pid_t pid = 0;
    {
        TrialCompile t(stuck.string(), constant_strategy(0.5));
        World::wait_until(
            [&] {
                std::ifstream in(w.root / "pid");
                return static_cast<bool>(in >> pid);
            },
            "子进程跑起来");
        EXPECT_FALSE(t.result());
        EXPECT_EQ(::kill(pid, 0), 0);
    }
    EXPECT_EQ(::kill(pid, 0), -1);
    EXPECT_EQ(errno, ESRCH);
}

// ---- 录制 ----

TEST(TraderRecorder, OneFilePerHourAndReopensAfterRestart) {
    World w;
    Events events;
    const std::string build(64, 'c');
    const Bbo q{.recv_ts = kNoon + kHourNs - 1, .instrument_id = 1, .bid = 1, .ask = 2};
    Bbo later = q;
    later.recv_ts = kNoon + kHourNs;
    {
        Recorder r(w.root / "rec", build, 0, events);
        r.step(kNoon);
        r.market(Venue::BinanceUm, q);
        r.raw(Venue::BinanceUm, q.recv_ts, 3, std::string_view("{\"a\":1}"));
        r.market(Venue::BinanceUm, later);
        r.close();
    }
    {
        Recorder r(w.root / "rec", build, 0, events); // 同一个小时里重启，接着写同一个文件
        r.market(Venue::BinanceUm, later);
        r.close();
        EXPECT_FALSE(r.stopped());
    }
    const fs::path dir = w.root / "rec/binance_um";
    EXPECT_EQ(read_log((dir / "market-20260301T12-cccccccc.rec").string()).size(), 1u);
    EXPECT_EQ(read_log((dir / "market-20260301T13-cccccccc.rec").string()).size(), 2u);
    RecReader raw((dir / "raw-20260301T12-cccccccc.rec").string());
    EXPECT_EQ(raw.header().kind, RecKind::Raw);
    EXPECT_TRUE(events.take().empty());
}

TEST(TraderRecorder, StopsWhenTheDiskIsNearlyFull) {
    World w;
    Events events;
    Recorder r(w.root / "rec", std::string(64, 'c'), INT64_MAX / 2, events);
    r.step(kNoon);
    r.market(Venue::BinanceUm, Bbo{.recv_ts = kNoon, .instrument_id = 1, .bid = 1, .ask = 2});
    r.step(kNoon + 11 * kSecondNs);
    EXPECT_TRUE(r.stopped());
    EXPECT_EQ(r.skipped(), 1u);
    const auto told = events.take();
    ASSERT_EQ(told.size(), 1u); // 只报一次
    EXPECT_EQ(told[0].kind, "recorder_stopped");
}

// ---- 结果文件 ----

TEST(TraderResults, KeepsLinesUntilTheDiskWorksAgain) {
    World w;
    const fs::path dir = w.root / "results";
    Results r(dir.string(), 42, {{101, approval::Mode::Paper}});
    r.event({.ts = 1, .kind = "restart", .scope = "all"});
    EXPECT_FALSE(r.flush()); // 目录还不存在
    EXPECT_EQ(r.pending(), 1u);
    fs::create_directories(dir);
    r.equity({.ts = kNoon, .account_id = 101, .strategy_id = 3, .equity = 5}, 1, 2);
    r.event({.ts = 2, .kind = "note", .scope = "all", .detail = {{"why", "坏字节\xff"}}});
    EXPECT_TRUE(r.flush());
    EXPECT_EQ(w.results("event").size(), 2u);
    EXPECT_EQ(w.results("event")[1]["seq"], 2);
    EXPECT_EQ(w.results("equity").size(), 1u);
}

// 直接喂给 admin 线程一串核心线程的消息，等它处理完、写完。
void through_admin(World& w, const std::vector<CoreOut>& messages, SavedState saved = {}) {
    const Config c = w.load();
    for (const auto& dir : {c.state_dir, c.results_dir})
        fs::create_directories(dir);
    Events events;
    std::atomic<std::size_t> given{0};
    static std::atomic<std::int64_t> boot{42}; // 每次的结果文件名要不一样
    Admin admin(c, ++boot, std::string(64, 'c'), std::move(saved), events,
                {.next =
                     [&](CoreOut& out) {
                         if (given == messages.size())
                             return false;
                         out = messages[given++];
                         return true;
                     },
                 .command = [](const AdminCmd&) {},
                 .metrics = [](std::string&) {},
                 .healthy = [] { return true; },
                 .clock = w.clock()});
    admin.start();
    World::wait_until([&] { return given == messages.size(); }, "消息都取走");
    admin.stop();
}

FillView fill_of(std::uint32_t account, std::uint32_t instrument, Side side, std::int64_t price,
                 std::int64_t qty, Money fee) {
    ExecReport r;
    r.ts_ns = kNoon;
    r.cl_id = 9;
    r.instrument_id = instrument;
    r.side = side;
    r.status = qty > 0 ? OrderStatus::Filled : OrderStatus::Canceled;
    r.fill_price = price;
    r.fill_qty = qty;
    r.fee = fee;
    return {.strategy_id = 3, .exec = {.recv_ts = kNoon, .account_id = account, .report = r}};
}

// 有人在这个账户上手工买卖了配置之外的币。那个品种的编号最高位是 1，数据库的列放不下，
// 灌库会永远停在这一行，后面所有账户的权益和成交都进不去。
TEST(TraderAdmin, AFillInAnUnknownInstrumentBecomesAnEvent) {
    World w;
    through_admin(w, {fill_of(101, 1, Side::Buy, 5'000'000, 100, 250),
                      fill_of(101, 0x80000005, Side::Sell, 123, 7, 11)});
    const auto fills = w.results("fill");
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0]["instrument_id"], 1);
    const auto told = w.events("foreign_fill");
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0]["scope"], "account:101");
    EXPECT_EQ(told[0]["detail"]["instrument_id"], 0x80000005);
    EXPECT_EQ(told[0]["detail"]["side"], -1);
    EXPECT_EQ(told[0]["detail"]["price"], 123);
    EXPECT_EQ(told[0]["detail"]["qty"], 7);
    EXPECT_EQ(told[0]["detail"]["fee"], 11);
    const auto saved = load_state((w.root / "state/state.json").string());
    EXPECT_EQ(saved.accounts.at(101).fees, 261); // 钱确实花了，照样累计
}

// 链上实盘的权益里没有 gas，回测和模拟盘是扣过的。不扣的话，衰减监控拿实盘和回测比，永远偏好看。
TEST(TraderAdmin, OnChainEquityRowsHaveTheGasTakenOut) {
    World w;
    w.config["refdata"] = kThreeVenues;
    w.config["venues"] = {
        {{"name", "uniswap_v3_arb"}, {"gateway", "fake"}, {"instruments", json::array({3})}}};
    w.config["accounts"] = {{{"account_id", 301},
                             {"venue", "uniswap_v3_arb"},
                             {"mode", "live"},
                             {"gateway", json::object()}},
                            {{"account_id", 302}, {"venue", "uniswap_v3_arb"}, {"mode", "paper"}}};
    // 一个 ETH 3000 美元，池子收 0.05%。gas 每次 0.01 美元
    constexpr Money kGas = 1'000'000, kEquity = 5'000 * kMoneyOne;
    // 卖一个：3000 × 0.0005 = 1.5；买一个：3000 × 0.0005 / 0.9995 = 1.500750375…
    const Money sold = 150'000'000 + kGas, bought = 150'075'038 + kGas;
    auto messages = [&](std::uint32_t account) {
        auto row = [&](std::int64_t minute) {
            return EquityView{.ts = kNoon + minute * kMinuteNs,
                              .account_id = account,
                              .strategy_id = 3,
                              .equity = kEquity};
        };
        AccountView a{};
        a.account_id = account;
        a.strategy_id = 3;
        return std::vector<CoreOut>{a,
                                    row(0),
                                    fill_of(account, 3, Side::Sell, 30'000'000, 10'000, sold),
                                    row(1),
                                    fill_of(account, 3, Side::Buy, 30'000'000, 10'000, bought),
                                    row(2),
                                    fill_of(account, 3, Side::Buy, 0, 0, kGas), // 回滚，只花了 gas
                                    row(3)};
    };
    auto equity = [&](std::uint32_t account) {
        std::vector<Money> out;
        for (const auto& e : w.results("equity"))
            if (e["account_id"] == account)
                out.push_back(e["equity"]);
        return out;
    };
    through_admin(w, messages(301));
    through_admin(w, messages(302));
    EXPECT_EQ(equity(301), (std::vector<Money>{kEquity, kEquity - kGas, kEquity - 2 * kGas,
                                               kEquity - 3 * kGas}));
    EXPECT_EQ(equity(302), (std::vector<Money>{kEquity, kEquity, kEquity, kEquity})); // 已经扣过了

    // 重启以后接着累计；换了策略从头算
    const std::string path = (w.root / "state/state.json").string();
    AccountView next{};
    next.account_id = 301;
    next.strategy_id = 4;
    const EquityView later{
        .ts = kNoon + kHourNs, .account_id = 301, .strategy_id = 3, .equity = kEquity};
    SavedState saved = load_state(path);
    saved.accounts[301] = {.strategy_id = 3, .marks = {}, .fees = 0, .funding = 0, .gas = 7};
    through_admin(w, {later, next, later}, saved);
    const auto rows = equity(301);
    ASSERT_EQ(rows.size(), 6u);
    EXPECT_EQ(rows[4], kEquity - 7);
    EXPECT_EQ(rows[5], kEquity);
}

// ---- 看门狗 ----

TEST(TraderWatchdog, SendsADatagramOnlyUnderSystemd) {
    ::unsetenv("NOTIFY_SOCKET");
    EXPECT_FALSE(notify_systemd("READY=1"));
    const std::string path = "/tmp/quant_notify_" + std::to_string(::getpid());
    ::unlink(path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    std::snprintf(at.sun_path, sizeof at.sun_path, "%s", path.c_str());
    ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof at), 0);
    ::setenv("NOTIFY_SOCKET", path.c_str(), 1);
    auto receive = [&] {
        char buf[64];
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        return std::string(buf, n > 0 ? static_cast<std::size_t>(n) : 0);
    };
    EXPECT_TRUE(notify_systemd("READY=1"));
    EXPECT_EQ(receive(), "READY=1");
    // 整个进程起来以后，自己会报 READY，再定时喂狗，退出时报 STOPPING
    {
        World w;
        w.start();
        EXPECT_EQ(receive(), "READY=1");
        EXPECT_EQ(receive(), "WATCHDOG=1");
        EXPECT_EQ(receive(), "WATCHDOG=1");
        // 有一个线程的心跳停了 5 秒，就不再喂
        const timeval limit{.tv_sec = 2, .tv_usec = 500'000}; // 平时每秒一条
        ASSERT_EQ(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit), 0);
        w.fake->set_stuck(true);
        int fed = 0;
        while (fed < 30 && receive() == "WATCHDOG=1")
            ++fed;
        EXPECT_LT(fed, 30);
        EXPECT_EQ(receive(), "");
        w.fake->set_stuck(false);
        EXPECT_EQ(receive(), "WATCHDOG=1");
        w.stop();
        std::string last;
        while ((last = receive()) == "WATCHDOG=1") {
        }
        EXPECT_EQ(last, "STOPPING=1");
    }
    ::unsetenv("NOTIFY_SOCKET");
    ::close(fd);
    ::unlink(path.c_str());
}

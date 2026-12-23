// 守护逻辑：用一个照剧本回答的假账户，不经过网络。三家交易所的适配在 venues_test.cpp。

#include <algorithm>
#include <deque>
#include <fstream>
#include <functional>

#include <boost/asio/co_spawn.hpp>

#include "local_http.hpp"
#include "world.hpp"

using namespace quant;
using namespace quant::guard;
using namespace quant::guard::test;

namespace {

constexpr std::int64_t kDay = 86'400'000'000'000;
constexpr std::int64_t kNoon = 20'000 * kDay + kDay / 2; // 第 20000 天的中午

// 剧本。测试直接改里面的数，下一次查询就看到。
struct Script {
    std::int64_t time_ns = kNoon;
    std::deque<std::int64_t> equity{1'000}; // 美元。每查一次往后走一个，停在最后一个
    std::vector<Position> positions;
    int orders = 0;
    bool offline = false, mute = false, cancel_fails = false;
    std::string check_error;
    std::function<void(std::int64_t band)> on_flatten; // 不给就是一次全平掉
    std::function<void()> on_cancel;

    int looks = 0, cancels = 0;
    std::vector<std::int64_t> bands; // 每次平仓用的价格带
};

class FakeVenue final : public Venue {
public:
    FakeVenue(asio::io_context& io, Script& s) : io_(io), s_(s) {}
    asio::awaitable<View> look() override {
        ++s_.looks;
        co_await asio::post(io_, asio::use_awaitable);
        while (s_.mute)
            co_await sleep_for(1ms);
        if (s_.offline)
            throw std::runtime_error("连不上");
        View v{.time_ns = s_.time_ns,
               .equity = s_.equity.front() * kMoneyOne,
               .positions = s_.positions};
        if (s_.equity.size() > 1)
            s_.equity.pop_front();
        co_return v;
    }
    asio::awaitable<void> cancel_all() override {
        ++s_.cancels;
        co_await asio::post(io_, asio::use_awaitable);
        if (s_.on_cancel)
            s_.on_cancel();
        if (s_.cancel_fails)
            throw std::runtime_error("撤不掉");
        s_.orders = 0;
    }
    asio::awaitable<std::string> flatten(std::int64_t band) override {
        s_.bands.push_back(band);
        co_await asio::post(io_, asio::use_awaitable);
        if (s_.on_flatten)
            s_.on_flatten(band);
        else
            s_.positions.clear();
        co_return "";
    }
    asio::awaitable<void> check() override {
        co_await asio::post(io_, asio::use_awaitable);
        if (!s_.check_error.empty())
            throw std::runtime_error(s_.check_error);
    }

private:
    asio::io_context& io_;
    Script& s_;
};

Position btc(std::int64_t notional) {
    return {.symbol = "BTC", .qty = "1", .notional = notional * kMoneyOne};
}

struct World {
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    std::optional<Guard> guard;

    // 账户号从 101 开始
    World(Config config, const std::vector<Script*>& scripts, bool dry_run = false) {
        config.port = 0;
        std::vector<std::unique_ptr<Venue>> venues;
        for (std::size_t i = 0; i < scripts.size(); ++i) {
            config.accounts.push_back({.id = 101 + static_cast<std::uint32_t>(i),
                                       .venue = core::Venue::Hyperliquid,
                                       .symbols = {"BTC", "ETH"},
                                       .max_exposure = 5'000 * kMoneyOne,
                                       .gateway = {}});
            venues.push_back(std::make_unique<FakeVenue>(io, *scripts[i]));
        }
        Marks marks = load_marks(config.state_dir + "/state.json");
        guard.emplace(io, tls, std::move(config), std::move(venues), std::move(marks), dry_run);
        guard->start();
    }
    template <class Pred> [[nodiscard]] bool until(Pred pred) { return run_until(io, pred); }
    // 再查 n 次
    [[nodiscard]] bool looks(const Script& s, int n) {
        return until([&, target = s.looks + n] { return s.looks >= target; });
    }
    std::string get(const std::string& path) {
        return http(io, tls, guard->port(), {.target = path}).body;
    }
    json state(std::size_t account = 0) { return json::parse(get("/state"))["accounts"][account]; }
    std::string metric(const std::string& name, int id = 101) {
        return test::metric(get("/metrics"),
                            "quant_guard_" + name + "{account=\"" + std::to_string(id) + "\"}");
    }
    net::HttpResponse command(const std::string& cmd, const std::string& scope) {
        return http(io, tls, guard->port(),
                    {.method = "POST",
                     .target = "/cmd",
                     .headers = {{"Content-Type", "application/json"}},
                     .body = json{{"cmd", cmd}, {"scope", scope}}.dump()});
    }
};

class GuardTest : public testing::Test {
protected:
    Dir dir;
    Script a;

    Config config() const {
        Config c;
        c.state_dir = dir.str();
        c.trader_port = 1; // 没人听，等于 trader 已经死了
        c.interval = 2ms;
        c.retry = 1ms;
        return c;
    }
    Mark saved(std::uint32_t id = 101) const { return load_marks(dir / "state.json").at(id); }
};

TEST_F(GuardTest, QuietWithinLimits) {
    a.positions = {btc(4'999)};
    a.orders = 3;
    a.equity = {1'000, 1'000, 951}; // 亏 4.9%
    World w(config(), {&a});
    ASSERT_TRUE(w.looks(a, 20));
    EXPECT_EQ(a.cancels, 0);
    EXPECT_TRUE(a.bands.empty());
    EXPECT_EQ(a.orders, 3);
    EXPECT_EQ(saved(), (Mark{.day = 20'000, .day_start = 1'000 * kMoneyOne}));

    EXPECT_EQ(w.metric("account_ok"), "1");
    EXPECT_EQ(w.metric("last_ok_age_seconds"), "0");
    EXPECT_EQ(w.metric("query_failures_total"), "0");
    EXPECT_EQ(w.metric("equity"), "951.00000000");
    EXPECT_EQ(w.metric("day_start_equity"), "1000.00000000");
    EXPECT_EQ(w.metric("day_loss_ratio"), "0.04900000");
    EXPECT_EQ(w.metric("tripped"), "0");
    EXPECT_EQ(w.metric("open_positions"), "1");
    EXPECT_EQ(w.metric("flatten_failures_total"), "0");
    EXPECT_EQ(w.metric("check_ok"), "1");
    EXPECT_NE(test::metric(w.get("/metrics"), "quant_guard_start_time_seconds"), "");
}

TEST_F(GuardTest, LossTripsLocksThenFlattens) {
    a.positions = {btc(1'000)};
    a.orders = 2;
    a.equity = {1'000, 1'000, 950}; // 正好 5%
    // 动手的时候，锁必须已经在盘上：这之后断电，重启要接着平
    bool locked_first = false;
    a.on_cancel = [&] { locked_first = a.cancels > 1 || saved().tripped; };
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return !a.bands.empty() && a.positions.empty(); }));
    EXPECT_TRUE(locked_first);
    EXPECT_EQ(a.orders, 0);
    EXPECT_EQ(a.bands, std::vector<std::int64_t>{500'000});

    // 权益回来了也不解锁，也不再下单
    a.equity = {1'000};
    ASSERT_TRUE(w.looks(a, 20));
    EXPECT_EQ(a.bands.size(), 1u);
    EXPECT_EQ(w.metric("tripped"), "1");
    EXPECT_EQ(w.metric("open_positions"), "0");
    EXPECT_EQ(w.metric("flatten_failures_total"), "0");
    EXPECT_NE(saved().reason.find("当日亏损 0.05"), std::string::npos) << saved().reason;
}

TEST_F(GuardTest, TellsTraderToHalt) {
    asio::io_context io; // 假的 trader 和守护跑在两个事件循环里，轮流转
    std::vector<json> got;
    app::LocalHttp trader(io, 0,
                          {.metrics = [] { return ""; },
                           .state = [] { return ""; },
                           .command =
                               [&](const std::string& body) {
                                   got.push_back(json::parse(body));
                                   return std::pair<unsigned, std::string>{200, "{}"};
                               }});
    trader.start();
    a.positions = {btc(6'000)};
    Config c = config();
    c.trader_port = trader.port();
    World w(std::move(c), {&a});
    const auto told = [&](std::size_t n) {
        return w.until([&] {
            io.poll();
            return got.size() == n;
        });
    };
    ASSERT_TRUE(told(1));
    EXPECT_EQ(got[0], (json{{"cmd", "halt"}, {"scope", "account:101"}}));
    // 清干净之后又冒出持仓，说明 trader 没停住，再说一次
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    ASSERT_TRUE(w.looks(a, 3));
    a.positions = {btc(10)};
    ASSERT_TRUE(told(2));
    io.stop();
}

// trader 还活着、还在下单
TEST_F(GuardTest, KeepsClearingWhatTheTraderAdds) {
    a.positions = {btc(6'000)}; // 市值超过上限 5000
    World w(config(), {&a});
    for (std::size_t round = 1; round <= 4; ++round) {
        ASSERT_TRUE(w.until([&] { return a.bands.size() == round && a.positions.empty(); }));
        ASSERT_TRUE(w.looks(a, 3));
        a.positions = {btc(10)};
        a.orders = 1;
    }
    ASSERT_TRUE(w.until([&] { return a.positions.empty() && a.orders == 0; }));
    // 每次都从最窄的价格带开始
    EXPECT_EQ(std::ranges::count(a.bands, 500'000), 5);
}

TEST_F(GuardTest, WidensBandUntilTheCap) {
    a.positions = {btc(6'000)};
    bool thick = false;
    a.on_flatten = [&](std::int64_t) {
        if (thick)
            a.positions.clear();
    };
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.bands.size() >= 7; }));
    // 翻倍到上限 5% 为止，之后每一轮都用上限再试，不会停
    EXPECT_EQ(std::vector(a.bands.begin(), a.bands.begin() + 7),
              (std::vector<std::int64_t>{500'000, 1'000'000, 2'000'000, 4'000'000, 5'000'000,
                                         5'000'000, 5'000'000}));
    EXPECT_GE(std::stoi(w.metric("flatten_failures_total")), 6);
    EXPECT_EQ(w.state()["price_band"], "0.05000000");
    thick = true;
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    ASSERT_TRUE(w.looks(a, 2));
    EXPECT_EQ(w.state()["price_band"], "0.00500000");
}

TEST_F(GuardTest, PartialFillsAndErrorsAreRetried) {
    a.positions = {btc(6'000), {.symbol = "ETH", .qty = "3", .notional = kMoneyOne}};
    a.cancel_fails = true; // 撤不掉也要平仓
    int calls = 0;
    a.on_flatten = [&](std::int64_t) {
        switch (++calls) {
        case 1:
            a.positions.pop_back();
            return;
        case 2:
            throw std::runtime_error("请求没发出去");
        case 3: // 结果没查到，下一步必须先看持仓，不能直接再下单
            a.offline = true;
            return;
        default:
            a.positions.clear();
        }
    };
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.offline; }));
    const std::size_t sent = a.bands.size();
    ASSERT_TRUE(w.looks(a, 20));
    EXPECT_EQ(a.bands.size(), sent);
    a.offline = false;
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(calls, 4);
    // 挂单一直撤不掉，就一直撤
    const int cancels = a.cancels;
    ASSERT_TRUE(w.until([&] { return a.cancels > cancels + 3; }));
}

TEST_F(GuardTest, RestartKeepsLockAndReference) {
    a.equity = {1'000, 1'000, 960};
    {
        World w(config(), {&a});
        ASSERT_TRUE(w.looks(a, 5));
    }
    { // 参照点还是 1000，不是重启后看到的 960
        a.equity = {955};
        World w(config(), {&a});
        ASSERT_TRUE(w.looks(a, 5));
        EXPECT_EQ(w.metric("day_start_equity"), "1000.00000000");
        EXPECT_EQ(w.metric("tripped"), "0");
        a.equity = {949};
        a.positions = {btc(10)};
        a.on_flatten = [](std::int64_t) {}; // 没平掉就退出了
        ASSERT_TRUE(w.until([&] { return !a.bands.empty(); }));
    }
    // 起来就接着平，不用再越线两次
    a.equity = {1'000};
    a.on_flatten = nullptr;
    a.looks = a.cancels = 0;
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(a.looks, 1);
    EXPECT_EQ(a.cancels, 1);
    EXPECT_EQ(w.metric("tripped"), "1");
}

TEST_F(GuardTest, ReferenceFollowsTheExchangeDay) {
    a.equity = {1'000, 1'000, 960};
    World w(config(), {&a});
    ASSERT_TRUE(w.looks(a, 5));
    a.time_ns += kDay;
    ASSERT_TRUE(w.until([&] { return saved().day == 20'001; }));
    EXPECT_EQ(saved().day_start, 960 * kMoneyOne);
    a.equity = {920}; // 比昨天的参照点亏 8%，比今天的亏 4.2%
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(w.metric("tripped"), "0");
    // 时钟回拨：不换回昨天
    a.time_ns -= kDay;
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(saved(), (Mark{.day = 20'001, .day_start = 960 * kMoneyOne}));
    a.equity = {911};
    ASSERT_TRUE(w.until([&] { return a.cancels > 0; }));
}

// 停了几天再启动，几天前的参照点不能拿来算今天的亏损
TEST_F(GuardTest, OldReferenceIsNotUsed) {
    app::write_atomically(dir / "state.json",
                          to_json({{101, {.day = 19'997, .day_start = 2'000 * kMoneyOne}}}));
    // 每次差得都太多，新的参照点一直认不下来
    a.equity = {1'000, 900, 800, 700, 600, 500, 500};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return saved().day == 20'000; }));
    EXPECT_EQ(saved().day_start, 500 * kMoneyOne);
    EXPECT_EQ(a.cancels, 0);
}

TEST_F(GuardTest, QueryFailuresOnlyAlarm) {
    a.positions = {btc(1'000)};
    a.equity = {1'000};
    Config c = config();
    c.patience = 100ms;
    testing::internal::CaptureStderr();
    {
        World w(std::move(c), {&a});
        ASSERT_TRUE(w.looks(a, 5));
        a.offline = true;
        a.equity = {500}; // 其实已经亏了一半，但是查不到
        ASSERT_TRUE(w.looks(a, 20));
        EXPECT_EQ(w.metric("account_ok"), "0");
        EXPECT_GE(std::stoi(w.metric("query_failures_total")), 19);
        EXPECT_EQ(w.metric("equity"), "1000.00000000"); // 最后一次查到的
        EXPECT_EQ(w.state()["error"], "连不上");
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(w.until([&] { return std::chrono::steady_clock::now() - start > 2'200ms; }));
        EXPECT_EQ(a.cancels, 0);
        EXPECT_TRUE(a.bands.empty());
        a.offline = false; // 查到了，还是要连着两次才动手
        ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    }
    const std::string log = testing::internal::GetCapturedStderr();
    const std::size_t first = log.find("【告警】0 秒没有查到账户了");
    EXPECT_NE(first, std::string::npos) << log;
    EXPECT_NE(log.find("【严重告警】", first), std::string::npos) << log;
    EXPECT_NE(log.find("查询恢复"), std::string::npos) << log;
}

TEST_F(GuardTest, OneOddReadingIsIgnored) {
    a.positions = {btc(10)};
    // 亏损、赚钱各跳一次又回来；失败的查询夹在中间不算数
    a.equity = {1'000, 1'000, 600, 1'000, 1'000, 1'600, 1'000};
    World w(config(), {&a});
    ASSERT_TRUE(w.looks(a, 12));
    EXPECT_EQ(a.cancels, 0);
    // 跨日时第一次读到的正好是坏的：不能拿它当参照点
    a.equity = {3'000, 1'000, 1'000};
    a.time_ns += kDay;
    ASSERT_TRUE(w.until([&] { return saved().day == 20'001; }));
    EXPECT_EQ(saved().day_start, 1'000 * kMoneyOne);
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(a.cancels, 0);
}

TEST_F(GuardTest, TripsOnSymbolOutsideTheList) {
    a.positions = {{.symbol = "DOGE", .qty = "", .notional = 0}};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(w.state()["reason"], "持有白名单之外的 DOGE");
}

TEST_F(GuardTest, ResetUnlocksAndTakesNewReference) {
    a.equity = {1'000, 1'000, 500};
    a.positions = {btc(10)};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    for (const auto& [cmd, scope] : std::vector<std::pair<std::string, std::string>>{
             {"reset", "account:1"}, {"reset", ""}, {"unlock", "all"}, {"reset", "account:101 "}})
        EXPECT_EQ(w.command(cmd, scope).status, 400) << cmd << scope;
    EXPECT_TRUE(saved().tripped);
    EXPECT_EQ(w.command("reset", "account:101").status, 200);
    EXPECT_FALSE(saved().tripped);
    ASSERT_TRUE(w.until([&] { return saved().day_start == 500 * kMoneyOne; }));
    a.positions = {btc(10)};
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(a.positions.size(), 1u);
    EXPECT_EQ(w.metric("tripped"), "0");
}

// 没有查到越线也能人工触发，而且不等下一个间隔
TEST_F(GuardTest, ManualTripActsAtOnce) {
    a.positions = {btc(10)};
    a.orders = 1;
    Config c = config();
    c.interval = 1h;
    World w(std::move(c), {&a});
    ASSERT_TRUE(w.until([&] { return a.looks == 1; }));
    ASSERT_TRUE(poll_until(w.io, [&] { return w.metric("check_ok") == "1"; }));
    EXPECT_EQ(w.command("trip", "all").status, 200);
    ASSERT_TRUE(w.until([&] { return a.positions.empty() && a.orders == 0; }));
    EXPECT_EQ(saved().reason, "人工命令");
}

TEST_F(GuardTest, AccountsDoNotBlockEachOther) {
    Script b, c3;
    b.positions = {btc(6'000)};
    c3.positions = {btc(10)};
    Config c = config();
    c.patience = 50ms;
    a.mute = true; // 一直不回答
    World w(std::move(c), {&a, &b, &c3});
    ASSERT_TRUE(w.until([&] { return b.positions.empty(); }));
    EXPECT_EQ(a.looks, 1);
    ASSERT_TRUE(poll_until(w.io, [&] { return w.metric("account_ok", 101) == "0"; }));
    EXPECT_EQ(w.metric("equity", 101), ""); // 没查到过就不输出，不能是 0
    EXPECT_EQ(w.metric("account_ok", 102), "1");
    EXPECT_EQ(w.metric("tripped", 102), "1");
    EXPECT_EQ(w.metric("tripped", 103), "0");
    EXPECT_EQ(c3.positions.size(), 1u);
}

TEST_F(GuardTest, UnwritableDiskDoesNotStopFlattening) {
    a.equity = {1'000};
    a.positions = {btc(10)};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return saved().day_start > 0; }));
    // 改名覆盖不了一个非空的目录，用 root 跑也一样
    std::filesystem::remove(dir / "state.json");
    std::filesystem::create_directories(dir / "state.json/x");
    a.equity = {500};
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(test::metric(w.get("/metrics"), "quant_guard_state_save_failing"), "1");
    EXPECT_EQ(w.command("reset", "all").status, 500); // 盘上改不了就不解锁
    EXPECT_EQ(w.metric("tripped"), "1");
    // 盘好了，锁要自己补上去
    std::filesystem::remove_all(dir / "state.json");
    ASSERT_TRUE(w.until([&] { return std::filesystem::exists(dir / "state.json"); }));
    EXPECT_TRUE(saved().tripped);
}

TEST_F(GuardTest, FailedCheckIsVisible) {
    a.check_error = "这个 Key 不能交易";
    World w(config(), {&a});
    ASSERT_TRUE(w.looks(a, 3));
    EXPECT_EQ(w.metric("check_ok"), "0");
    EXPECT_EQ(w.state()["check_error"], a.check_error);
}

TEST_F(GuardTest, DryRunTouchesNothing) {
    a.equity = {1'000, 1'000, 500};
    a.positions = {btc(10)};
    a.orders = 1;
    testing::internal::CaptureStderr();
    {
        Config c = config();
        c.patience = 50ms;
        World w(std::move(c), {&a}, true);
        ASSERT_TRUE(w.looks(a, 10));
        a.mute = true; // 演练时交易所不回答，也要说出来
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(w.until([&] { return std::chrono::steady_clock::now() - start > 1'200ms; }));
    }
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_NE(log.find("演练，不动手"), std::string::npos);
    EXPECT_NE(log.find("一直没有回答"), std::string::npos) << log;
    EXPECT_EQ(log.find("【触发】"), std::string::npos) << log;
    EXPECT_EQ(a.cancels, 0);
    EXPECT_TRUE(a.bands.empty());
    EXPECT_FALSE(std::filesystem::exists(dir / "state.json"));
}

// 参照点只剩零头时，比例会大得离谱，不能溢出把进程带走
TEST_F(GuardTest, TinyReferenceDoesNotOverflow) {
    app::write_atomically(dir / "state.json", to_json({{101, {.day = 20'000, .day_start = 1}}}));
    a.equity = {50'000'000'000};
    World w(config(), {&a});
    ASSERT_TRUE(w.looks(a, 3));
    EXPECT_EQ(w.metric("day_loss_ratio"), "-1000000.00000000");
}

TEST(GuardMarks, RoundTripAndCorruptFiles) {
    Dir dir;
    const std::string path = dir / "state.json";
    EXPECT_TRUE(load_marks(path).empty());
    const Marks marks{{7, {.day = 3, .day_start = 12}},
                      {101,
                       {.day = 20'000,
                        .day_start = kMoneyOne,
                        .tripped = true,
                        .reason = "当日亏损",
                        .tripped_ns = 5}}};
    const std::string good = to_json(marks);
    const auto load = [&](const std::string& text) {
        std::ofstream(path) << text;
        return load_marks(path);
    };
    EXPECT_EQ(load(good), marks);
    const auto broken = [&](const std::string& from, const std::string& to) {
        std::string text = good;
        text.replace(text.find(from), from.size(), to);
        return text;
    };
    for (const std::string& bad :
         {std::string(), good.substr(0, good.size() / 2), std::string("[]"), std::string("{}"),
          broken("\"version\": 1", "\"version\": 2"), broken("\"7\"", "\"07\""),
          broken("\"7\"", "\"x\""), broken("\"tripped\": true", "\"tripped\": 1"),
          broken("\"tripped\": true", "\"triped\": true"), broken("\"0.00000012\"", "\"-1\""),
          broken("\"0.00000012\"", "12"), broken("\"day\": 3", "\"day\": -3")})
        EXPECT_THROW(load(bad), std::exception) << bad;
    std::filesystem::remove(path);
    std::filesystem::create_directory(path); // 在，但是读不出来
    EXPECT_THROW(load_marks(path), std::exception);
}

TEST(GuardOrderId, NeverRepeatsAndNeverLooksLikeTheTraders) {
    std::uint64_t last = 0;
    for (int i = 0; i < 100'000; ++i) {
        const std::uint64_t id = next_order_id();
        ASSERT_GT(id, last);
        ASSERT_NE(id >> 63, 0u);
        last = id;
    }
}

} // namespace

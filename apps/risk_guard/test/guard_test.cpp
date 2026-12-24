// 守护逻辑：用一个照剧本回答的假账户，不经过网络。三家交易所的适配在 venues_test.cpp。

#include <algorithm>
#include <cstdlib>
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

constexpr std::int64_t kFail = INT64_MIN; // 放在 equity 里：这一次查询失败

// 剧本。测试直接改里面的数，下一次查询就看到。
struct Script {
    std::int64_t time_ns = kNoon;
    std::deque<std::int64_t> equity{1'000}; // 美元。每查一次往后走一个，停在最后一个
    std::vector<Position> positions;
    int orders = 0;
    bool offline = false, mute = false, cancel_fails = false;
    bool thin = false; // 平仓时对手单不够
    bool check_hangs = false;
    std::string check_error;
    std::function<void(std::int64_t band)> on_flatten; // 不给就是一次全平掉
    std::function<void()> on_cancel;

    int looks = 0, cancels = 0, checks = 0, halts = 0;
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
        const std::int64_t equity = s_.equity.front();
        if (s_.equity.size() > 1)
            s_.equity.pop_front();
        if (equity == kFail)
            throw std::runtime_error("这次没查到");
        co_return View{
            .time_ns = s_.time_ns, .equity = equity * kMoneyOne, .positions = s_.positions};
    }
    asio::awaitable<void> cancel_all(bool) override {
        ++s_.cancels;
        co_await asio::post(io_, asio::use_awaitable);
        if (s_.on_cancel)
            s_.on_cancel();
        if (s_.cancel_fails)
            throw std::runtime_error("撤不掉");
        s_.orders = 0;
    }
    asio::awaitable<Flattened> flatten(std::int64_t band) override {
        s_.bands.push_back(band);
        co_await asio::post(io_, asio::use_awaitable);
        if (s_.on_flatten)
            s_.on_flatten(band);
        else
            s_.positions.clear();
        co_return Flattened{.thin = s_.thin};
    }
    void halt() override { ++s_.halts; }
    asio::awaitable<void> check() override {
        ++s_.checks;
        co_await asio::post(io_, asio::use_awaitable);
        while (s_.check_hangs)
            co_await sleep_for(1ms);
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

// 假的 trader：记下收到的命令，照 status 回答。它有自己的事件循环，要有人轮着转它。
struct Trader {
    asio::io_context io;
    std::vector<json> got;
    std::function<unsigned()> status = [] { return 200U; };
    app::LocalHttp http{
        io, 0, {.metrics = {}, .state = {}, .command = [this](const std::string& body) {
                    got.push_back(json::parse(body));
                    return std::pair{status(), std::string("{}")};
                }}};
    Trader() { http.start(); }
    ~Trader() { io.stop(); }
};

struct World {
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    std::string state_dir;
    std::optional<Guard> guard;

    // 账户号从 101 开始
    World(Config config, const std::vector<Script*>& scripts, bool dry_run = false)
        : state_dir(config.state_dir) {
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
        return test::command(io, tls, guard->port(), state_dir, cmd, scope);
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
    EXPECT_TRUE(poll_until(w.io, [&] { return w.metric("check_ok") == "1"; }));
    EXPECT_NE(test::metric(w.get("/metrics"), "quant_guard_start_time_seconds"), "");
}

// 一次都没查成功过，不能说自己是好的
TEST_F(GuardTest, NotOkBeforeTheFirstAnswer) {
    a.mute = true;
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.looks == 1; }));
    EXPECT_EQ(w.metric("account_ok"), "0");
    EXPECT_EQ(w.metric("last_ok_age_seconds"), "+Inf");
    EXPECT_EQ(w.metric("query_failures_total"), "0");
    EXPECT_TRUE(w.state()["last_ok_age_seconds"].is_null());
    EXPECT_FALSE(w.state()["ok"].get<bool>());
    EXPECT_EQ(w.state()["error"], "还没有查成功过");
    a.mute = false;
    EXPECT_TRUE(poll_until(w.io, [&] { return w.metric("account_ok") == "1"; }));
    EXPECT_EQ(w.metric("last_ok_age_seconds"), "0");
    EXPECT_EQ(w.state()["error"], "");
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
    Trader trader;
    a.positions = {btc(6'000)};
    const auto with_trader = [&] {
        Config c = config();
        c.trader_port = trader.http.port();
        return c;
    };
    {
        World w(with_trader(), {&a});
        const auto until = [&](auto pred) {
            return w.until([&] {
                trader.io.poll();
                return pred();
            });
        };
        const auto told = [&](std::size_t n) {
            return until([&] { return trader.got.size() == n; });
        };
        ASSERT_TRUE(told(1));
        EXPECT_EQ(trader.got[0], (json{{"cmd", "halt"}, {"scope", "account:101"}}));
        // 它答应了，账户也清干净了，就不用再说
        ASSERT_TRUE(until([&, n = a.looks] { return a.looks > n + 50; }));
        EXPECT_EQ(trader.got.size(), 1u);
        // 清干净之后又冒出持仓，说明 trader 没停住，再说一次
        a.positions = {btc(10)};
        ASSERT_TRUE(told(2));
    }
    // 重启之后还锁着，也要说一次：这期间 trader 可能也重启过
    World w(with_trader(), {&a});
    ASSERT_TRUE(w.until([&] {
        trader.io.poll();
        return trader.got.size() == 3;
    }));
}

// 第一次没说成要接着说：trader 还活着、还在补仓的话，两边就一直对着下单
TEST_F(GuardTest, KeepsTellingTheTraderUntilItAnswers) {
    Trader trader;
    trader.status = [&] { return trader.got.size() <= 2 ? 503U : 200U; };
    a.positions = {btc(6'000)}; // 一次就平掉
    Config c = config();
    c.trader_port = trader.http.port();
    World w(std::move(c), {&a});
    const auto until = [&](auto pred) {
        return w.until([&] {
            trader.io.poll();
            return pred();
        });
    };
    ASSERT_TRUE(until([&] { return trader.got.size() == 3; }));
    ASSERT_TRUE(until([&, n = a.looks] { return a.looks > n + 50; }));
    EXPECT_EQ(trader.got.size(), 3u); // 它答应了，就不说了
    // 答应了，持仓却又冒出来，平掉马上又补上：隔几次就要再说
    a.on_flatten = [](std::int64_t) {};
    a.positions = {btc(10)};
    ASSERT_TRUE(until([&] { return trader.got.size() >= 6; }));
    a.on_flatten = nullptr;
    ASSERT_TRUE(until([&] { return a.positions.empty(); }));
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
    a.thin = true;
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
    // 一直平不掉的时候，挂单也要接着撤
    ASSERT_TRUE(w.until([&] { return a.cancels >= 4; }));
    thick = true;
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    ASSERT_TRUE(w.looks(a, 2));
    EXPECT_EQ(w.state()["price_band"], "0.00500000");
}

// 单子被拒、没发出去，和价格没有关系：放宽了，等交易所恢复，第一张单就成交在最差的价格上
TEST_F(GuardTest, BandStaysWhenNoOrderReachedTheBook) {
    a.positions = {btc(6'000)};
    int calls = 0;
    a.on_flatten = [&](std::int64_t) {
        if (++calls == 3)
            throw std::runtime_error("请求没发出去");
    };
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.bands.size() >= 12; }));
    EXPECT_EQ(std::ranges::count(a.bands, 500'000), std::ssize(a.bands));
    EXPECT_GE(a.cancels, 2);
    a.thin = true; // 恢复了，这时才是真的不够
    ASSERT_TRUE(w.until([&] { return a.bands.back() == 1'000'000; }));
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
    const Log log(dir);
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
        ASSERT_TRUE(poll_until(w.io, [&] { return log.has("【严重告警】"); }));
        EXPECT_EQ(a.cancels, 0);
        EXPECT_TRUE(a.bands.empty());
        a.offline = false; // 查到了，还是要连着两次才动手
        ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    }
    const std::string text = log.text();
    const std::size_t first = text.find(" 秒没有查到账户了");
    EXPECT_NE(first, std::string::npos) << text;
    EXPECT_EQ(text.rfind("【严重告警】", first), std::string::npos) << text; // 先轻后重
    EXPECT_NE(text.find("查询恢复"), std::string::npos) << text;
}

// 间隔配得长，两次查询之间本来就要等这么久，不能当成断线
TEST_F(GuardTest, LongIntervalIsNotAnOutage) {
    Config c = config();
    c.patience = 400ms;
    c.interval = 1'500ms;
    const Log log(dir);
    World w(std::move(c), {&a});
    ASSERT_TRUE(w.looks(a, 3));
    EXPECT_FALSE(log.has("秒没有查到账户了")) << log.text();
    a.mute = true; // 真的断了，照样要报
    ASSERT_TRUE(poll_until(w.io, [&] { return log.has("秒没有查到账户了"); }));
}

TEST_F(GuardTest, OneOddReadingIsIgnored) {
    a.positions = {btc(10)};
    // 亏损、赚钱各跳一次又回来。隔开的两次不能加在一起算
    a.equity = {1'000, 1'000, 600, 1'000, 1'000, 1'600, 1'000, 600, kFail, 1'000, 600, 1'000};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.equity.size() == 1; }));
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(a.cancels, 0);
    // 跨日时第一次读到的正好是坏的：不能拿它当参照点
    a.equity = {3'000, 1'000, 1'000};
    a.time_ns += kDay;
    ASSERT_TRUE(w.until([&] { return saved().day == 20'001; }));
    EXPECT_EQ(saved().day_start, 1'000 * kMoneyOne);
    ASSERT_TRUE(w.looks(a, 5));
    EXPECT_EQ(a.cancels, 0);
}

// 越线、没查到、又越线：没查到的那次既不算越线，也不能证明回来了
TEST_F(GuardTest, FailedQueryBetweenTwoBreachesStillTrips) {
    a.positions = {btc(10)};
    a.equity = {1'000, 1'000, 600, kFail, 600, 1'000};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(w.metric("tripped"), "1");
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

// 本机上谁都连得到这个端口。trader 那个用户被攻破以后，要是能一直发 reset，
// 守护就永远攒不够连续两次越线，等于被关掉
TEST_F(GuardTest, FloodOfResetsWithoutTheTokenDoesNotHoldItBack) {
    a.equity = {1'000, 1'000, 100};
    a.positions = {btc(10)};
    Config c = config();
    c.interval = 50ms; // 比发 reset 的间隔长
    World w(std::move(c), {&a});
    const auto status = [&](const json& token) {
        return post_cmd(w.io, w.tls, w.guard->port(),
                        {{"cmd", "reset"}, {"scope", "all"}, {"token", token}})
            .status;
    };
    ASSERT_TRUE(poll_until(w.io, [&] {
        EXPECT_EQ(
            post_cmd(w.io, w.tls, w.guard->port(), {{"cmd", "reset"}, {"scope", "all"}}).status,
            403);
        return a.positions.empty();
    }));
    const std::string right = reset_token(dir.str());
    std::string wrong = right;
    wrong.back() = wrong.back() == '0' ? '1' : '0';
    for (const json& token : {json(), json(1), json(""), json(wrong), json(right + "0")})
        EXPECT_EQ(status(token), 403) << token;
    EXPECT_TRUE(saved().tripped);
    using std::filesystem::perms;
    EXPECT_EQ(std::filesystem::status(dir / "reset_token").permissions(),
              perms::owner_read | perms::owner_write);
    EXPECT_EQ(w.get("/state").find(right), std::string::npos);
    EXPECT_EQ(status(right), 200);
    EXPECT_FALSE(saved().tripped);
}

// 误触发时人最想做的就是马上止住：解锁之后，这一轮剩下的不能接着平
TEST_F(GuardTest, ResetStopsTheRoundInProgress) {
    a.positions = {btc(6'000)};
    a.on_flatten = [](std::int64_t) {};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return !a.bands.empty(); }));
    EXPECT_EQ(a.halts, 0);
    a.positions = {btc(10)}; // 不越线，但是锁着就会接着平
    EXPECT_EQ(w.command("reset", "all").status, 200);
    EXPECT_EQ(a.halts, 1); // 正在发的那一批也要停手，各家的停法在 venues_test
    const std::size_t sent = a.bands.size();
    ASSERT_TRUE(w.looks(a, 20));
    EXPECT_EQ(a.bands.size(), sent);
    EXPECT_EQ(a.positions.size(), 1u);
}

// 解锁之后从头算：之前那次越线、之前等着确认的参照点，都不能和之后的凑成一对
TEST_F(GuardTest, ResetForgetsHalfFinishedDecisions) {
    a.equity = {1'000, 990};
    a.positions = {btc(6'000)};
    Config c = config();
    c.interval = 1h; // 只有 reset 会叫醒它
    World w(std::move(c), {&a});
    ASSERT_TRUE(poll_until(w.io, [&] { return w.metric("equity") == "1000.00000000"; }));
    EXPECT_EQ(w.command("reset", "all").status, 200);
    ASSERT_TRUE(poll_until(w.io, [&] { return w.metric("equity") == "990.00000000"; }));
    EXPECT_EQ(w.metric("tripped"), "0");
    EXPECT_EQ(saved().day_start, 0);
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

// 人工触发时存不了盘：照样平仓，但要告诉下命令的人这把锁重启会丢
TEST_F(GuardTest, ManualTripReportsAnUnwritableDisk) {
    a.positions = {btc(10)};
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return saved().day_start > 0; }));
    std::filesystem::remove(dir / "state.json");
    std::filesystem::create_directories(dir / "state.json/x");
    EXPECT_EQ(w.command("trip", "account:101").status, 500);
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
}

// 没通过就勤着点查，人改好了马上能看到；通过了隔 60 倍的时间再查
TEST_F(GuardTest, CheckIsRepeated) {
    a.check_error = "这个 Key 不能交易";
    Config c = config();
    c.recheck = 20ms;
    World w(std::move(c), {&a});
    ASSERT_TRUE(w.until([&] { return a.checks >= 3; }));
    EXPECT_EQ(w.metric("check_ok"), "0");
    EXPECT_EQ(w.state()["check_error"], a.check_error);
    a.check_error.clear();
    ASSERT_TRUE(poll_until(w.io, [&] { return w.metric("check_ok") == "1"; }));
    const int checks = a.checks;
    ASSERT_TRUE(w.looks(a, 50)); // 至少 100 毫秒
    EXPECT_EQ(a.checks, checks);
    ASSERT_TRUE(w.until([&] { return a.checks > checks; }));
}

// 核对要问的东西多，哪个接口卡住都可能很久。这段时间照样要盯着、照样要能动手
TEST_F(GuardTest, StuckCheckDoesNotBlindTheAccount) {
    a.positions = {btc(10)};
    a.check_hangs = true;
    World w(config(), {&a});
    ASSERT_TRUE(w.until([&] { return a.checks == 1; }));
    ASSERT_TRUE(w.looks(a, 10));
    EXPECT_EQ(w.command("trip", "all").status, 200);
    ASSERT_TRUE(w.until([&] { return a.positions.empty(); }));
    EXPECT_EQ(a.checks, 1); // 上一次没完，不再开新的
    EXPECT_EQ(w.metric("check_ok"), "");
}

// 协程里冒出没料到的异常：退出码 3，由 systemd 拉起来
TEST(GuardExit, UnexpectedErrorExitsWithThree) {
    EXPECT_EXIT(
        {
            asio::io_context io;
            asio::post(io, [] { throw std::runtime_error("没料到"); });
            run_or_exit(io);
            std::_Exit(0);
        },
        testing::ExitedWithCode(3), "致命错误：没料到");
}

TEST_F(GuardTest, DryRunTouchesNothing) {
    a.equity = {1'000, 1'000, 500};
    a.positions = {btc(10)};
    a.orders = 1;
    const Log log(dir);
    {
        Config c = config();
        c.patience = 50ms;
        World w(std::move(c), {&a}, true);
        ASSERT_TRUE(w.looks(a, 10));
        a.mute = true; // 演练时交易所不回答，也要说出来
        ASSERT_TRUE(poll_until(w.io, [&] { return log.has("一直没有回答"); }));
    }
    EXPECT_TRUE(log.has("演练，不动手")) << log.text();
    EXPECT_FALSE(log.has("【触发】")) << log.text();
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

#pragma once

// 真网关的端到端测试：交易进程的线程、真的网关、真的 .wasm、一个实盘账户，只有交易所是本机假的。
//
// 真网关自己看系统时间，所以这里的时钟是真的，不能一步步拨。假交易所跑在测试线程上，
// 等一件事发生都用 until：它一边转交易所的事件循环、推行情，一边看条件，不睡固定时间。
// pump（固定时长）只用在两种地方：证明这段时间里什么都没有发生；让一件事慢到超过某个时限。
// 要等「下一根收盘线」时，把交易所的钟拨到快要整分钟（或整点），不用真等一分钟。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <csignal>
#include <sys/wait.h>

#include <boost/asio/executor_work_guard.hpp>

#include "world.hpp"

namespace quant::trader::test {

// 资金费的测试里每个整点都结算，每小时的费率（10^-8）不一样，用错了哪一次都看得出来。
inline std::int64_t rate_at(std::int64_t hour_ns) {
    return 10'000 + hour_ns / kHourNs % 100 * 10;
}

struct LiveWorld : World {
    boost::asio::io_context io;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work{
        io.get_executor()};
    std::function<void()> feed = [] {}; // 推一轮行情，每 50 毫秒一次
    std::uint16_t port = 0;             // 假交易所的。子进程里没有假交易所，只有这个端口
    Trader::Factory factory;
    std::atomic<std::int64_t> skew_ns{0}; // 进程的钟比本机快多少。真网关自己看的那只拨不动

    explicit LiveWorld(const fs::path& where = {}) : World(core::utc_now_ns(), where) {
        config["history_minutes"] = 30;
        config["min_free_gb"] = 0;
        config["tick_ms"] = 50;
    }

    void secret(const char* name, const json& body) {
        put(root / name, body.dump());
        fs::permissions(root / name, fs::perms::owner_read | fs::perms::owner_write);
    }

    void start() {
        trader = std::make_unique<Trader>(
            load(), [this] { return core::utc_now_ns() + skew_ns; }, factory);
        trader->start();
    }
    // 只有一个模拟账户，手里已经有仓位：上一次运行的存盘。真网关只收行情，不要 Key。
    void on_paper(const char* venue, Money cash, std::int64_t held) {
        config["accounts"] = {{{"account_id", 101}, {"venue", venue}, {"mode", "paper"}}};
        put(root / "state/paper-101.json",
            json{{"account_id", 101},
                 {"strategy_id", 3},
                 {"cash", cash},
                 {"fees", 0},
                 {"funding", 0},
                 {"positions", {{{"instrument_id", instrument_}, {"position", held}}}},
                 {"settlements", json::array()}}
                .dump());
    }

    // 现在几点。离整分钟不到 5 秒就先等它过去。
    // 假交易所的钟拨在整分钟前几秒，进程看的是本机的钟。启动的当口本机正好跨过整分钟的话，进程以为
    // 这一分钟已经收盘，把交易所还没推的那一根算作历史，第一根实时线就要再等一分钟，超过 until
    // 的时限
    static std::int64_t now_clear_of_the_minute() {
        const std::int64_t left = kMinuteNs - core::utc_now_ns() % kMinuteNs;
        if (left < 5 * kSecondNs)
            std::this_thread::sleep_for(std::chrono::nanoseconds(left));
        return core::utc_now_ns();
    }

    template <class Pred>
    void until(Pred pred, const char* what, std::chrono::seconds limit = std::chrono::seconds(60)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!pred()) {
            if (std::chrono::steady_clock::now() > deadline)
                throw std::runtime_error(std::string("一直没等到：") + what + "\n" +
                                         (trader ? state().dump(1) : ""));
            feed();
            // 条件里多半要访问运维接口，每次一条新连接。看得太勤，几条测试一起跑会把
            // 本机的临时端口用光
            io.run_for(std::chrono::milliseconds(50));
        }
    }
    void pump(std::chrono::milliseconds how_long) {
        const auto end = std::chrono::steady_clock::now() + how_long;
        until([&] { return std::chrono::steady_clock::now() >= end; }, "时间到");
    }

    // 退出要等交易所的撤单回报，而交易所在这个线程上，所以换个线程去停。返回用了多久。
    std::chrono::milliseconds stop() {
        const auto begin = std::chrono::steady_clock::now();
        auto done = std::async(std::launch::async, [this] { trader->stop(); });
        until([&] { return done.wait_for(std::chrono::seconds(0)) == std::future_status::ready; },
              "进程退出");
        done.get();
        trader.reset();
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin);
    }

    // 撤完单、按快照接管了持仓。
    void recovered() {
        until(
            [&] {
                const json a = account(101);
                return !a.is_null() && a["phase"] != "reconciling";
            },
            "启动恢复");
    }
    double metric_of(const std::string& name) const {
        return metric("\n" + http("GET", "/metrics").body, name);
    }
    // 从现在起再对一次账，对得上：没有品种因为正在下单而跳过，也没有差额。
    void reconciled(const std::string& position_now) {
        until(
            [&] {
                const std::string m = http("GET", "/metrics").body;
                return metric(m, "quant_trader_reconcile_skipped_in_a_row{account=\"101\","
                                 "strategy=\"3\"}") == 0 &&
                       position(101, instrument_) == position_now;
            },
            "对完账");
        const json positions = state()["positions"];
        EXPECT_FALSE(positions.empty());
        for (const auto& p : positions)
            EXPECT_EQ(std::stod(p["venue_diff"].get<std::string>()), 0) << p;
        EXPECT_EQ(account(101)["state"], "active");
    }
    // 结果文件里的成交加起来有多少，带方向。
    std::int64_t filled() const {
        std::int64_t n = 0;
        for (const auto& f : results("fill")) {
            EXPECT_EQ(f["mode"], "live");
            n += f["side"].get<std::int64_t>() * f["qty"].get<std::int64_t>();
        }
        return n;
    }

    // 补历史预热：第一根实时线（live_ns 收盘）之前，策略已经按顺序看过 history_minutes 分钟，
    // 一分钟不缺，价格都对。进程退出以后再看。
    void warmed_up(std::int64_t live_ns, double low, double high) const {
        std::vector<std::int64_t> history;
        for (const auto& c : calls()) {
            if (c.head.now_ns >= live_ns)
                break;
            history.push_back(c.head.now_ns);
            ASSERT_EQ(c.bars.size(), 1u);
            EXPECT_EQ(c.bars[0].instrument_id, instrument_);
            EXPECT_EQ(c.bars[0].open_time_ns, c.head.now_ns - kMinuteNs);
            EXPECT_GE(c.bars[0].close, low);
            EXPECT_LE(c.bars[0].close, high);
        }
        const auto wanted = config["history_minutes"].get<std::size_t>();
        ASSERT_EQ(history.size(), wanted);
        for (std::size_t i = 0; i < wanted; ++i)
            EXPECT_EQ(history[i], live_ns - static_cast<std::int64_t>(wanted - i) * kMinuteNs);
        EXPECT_TRUE(events("short_history").empty());
    }

    // 第 boot 次启动的策略已经看过 close 收盘的那一分钟。
    void saw(std::size_t boot, std::int64_t close) {
        until(
            [&] {
                const auto logs = input_logs();
                // 刚建好、文件头还没写进去的，读的时候会当成损坏
                if (logs.size() != boot ||
                    fs::file_size(logs.back()) <= sizeof(wasm::InputLogHeader))
                    return false;
                const auto all = calls_in(logs.back());
                return !all.empty() && all.back().head.now_ns >= close;
            },
            "策略看到这一分钟");
    }
    // 每次启动，从预热的第一根起一分钟不缺，看到的都是那一刻（含）为止最近一次结算的费率。
    // 返回有多少分钟是几次启动都看过的：它们看到的也就一样。进程退出以后再看。
    std::size_t saw_settled_rates() const {
        std::set<std::int64_t> minutes;
        std::size_t calls = 0;
        for (const auto& log : input_logs()) {
            const std::string name = log.stem().string();
            const std::int64_t boot = std::stoll(name.substr(name.rfind('-') + 1));
            std::int64_t close =
                boot - boot % kMinuteNs - config["history_minutes"].get<std::int64_t>() * kMinuteNs;
            for (const auto& c : calls_in(log)) {
                close += kMinuteNs;
                ++calls;
                minutes.insert(close);
                EXPECT_EQ(c.head.now_ns, close) << name;
                EXPECT_EQ(c.bars.at(0).funding_rate,
                          to_double(rate_at(close - close % kHourNs), kMoneyExp))
                    << name << " 整点后 " << close % kHourNs / kMinuteNs << " 分钟";
            }
        }
        return calls - minutes.size();
    }

    // 假交易所里和资金费有关的几个动作。
    struct FundingVenue {
        const char* name;
        std::int64_t held; // 持仓，和它按标记价格值多少钱
        Money value;
        std::vector<std::uint8_t> strategy;
        std::function<void(std::int64_t at_ns)> clock; // 把交易所的钟拨到这一刻
        std::function<void(std::int64_t hour_ns, std::int64_t rate)> settle; // 这次从现在起查得到
        std::function<std::int64_t()> asked;                                 // 网关查过几次结算结果
    };
    // 一个模拟账户前后启动三次，每小时结算一次资金费。策略每一分钟看到的费率，都要是那一刻为止最近
    // 一次结算的，跑着的时候看到的和重启以后补的一样。钱只有跑着的时候结算的才记，一次记一笔。
    //
    // 哪些算「启动之后才结算的」，网关按交易所的钟分，所以交易所和进程的钟一起往前拨，不用真等到整点。
    void settled_funding_across_three_starts(const FundingVenue& v) {
        const std::int64_t first = (core::utc_now_ns() / kHourNs + 2) * kHourNs;
        const auto hour = [&](int n) { return first + n * kHourNs; };
        const auto settle = [&](int n) { v.settle(hour(n), rate_at(hour(n))); };
        const auto clock_at = [&](std::int64_t at) {
            v.clock(at);
            skew_ns = at - core::utc_now_ns();
        };
        const auto start_at = [&](std::int64_t at) {
            clock_at(at);
            start();
        };
        const auto asked_again = [&] {
            until([&, before = v.asked()] { return v.asked() > before; }, "网关去查结算的结果");
        };
        on_paper(v.name, v.value, v.held); // 一半现金一半仓位，正好是策略要的，三次都不用下单
        strategy(3, 101, v.strategy, {instrument_});
        config["history_minutes"] = 600; // 起点要在本机的钟之前，Hyperliquid 会核对
        for (int n = -20; n < 0; ++n)
            settle(n);

        Money paid = 0;
        const auto pay = [&](int n) {
            paid += mul_div_round(v.value, rate_at(hour(n)), kMoneyOne);
            until([&] { return account(101)["funding"] == format_fixed(paid, kMoneyExp); },
                  "记这次结算");
        };
        const auto stop_and_check = [&] { // 两本账：模拟账户自己存盘的，和核心线程算了给人看的
            stop();
            EXPECT_EQ(saved_paper(101)["funding"], paid);
            EXPECT_EQ(saved_paper(101)["cash"], v.value - paid);
            const json state = json::parse(read_all((root / "state/state.json").string()));
            EXPECT_EQ(state["accounts"]["101"]["funding"], paid);
        };

        // 跑着的时候结算。结果过一会儿才查得到，整点收盘的那根线要等它
        start_at(hour(0) - 10 * kMinuteNs + 5 * kSecondNs);
        recovered();
        saw(1, hour(0) - 10 * kMinuteNs);
        clock_at(hour(0) + 5 * kSecondNs);
        asked_again();
        settle(0);
        saw(1, hour(0));
        pay(0);
        stop_and_check();

        // 停着的时候结算过两次：补给策略看，不记账。之后又结算一次
        settle(1);
        settle(2);
        start_at(hour(2) + 30 * kMinuteNs + 5 * kSecondNs);
        recovered();
        saw(2, hour(2) + 30 * kMinuteNs);
        settle(3);
        clock_at(hour(3) + 5 * kSecondNs);
        saw(2, hour(3));
        pay(3);
        stop_and_check();

        // 刚结算完就启动，头一次还查不到。K 线在等它，Hyperliquid 要等 K 线来了场所才通
        settle(4);
        const std::int64_t before = v.asked();
        start_at(hour(5) + 5 * kSecondNs);
        until([&] { return v.asked() > before; }, "补历史，还差最近的一次");
        settle(5);
        saw(3, hour(5));
        stop_and_check();

        EXPECT_GT(saw_settled_rates(), 300u);
        EXPECT_TRUE(results("fill").empty());
    }

    std::uint32_t instrument_ = 1;
};

// 一直跑到被父进程杀掉。父进程自己没了就退出，不留孤儿。
inline void run_until_killed(LiveWorld& w) {
    w.port = static_cast<std::uint16_t>(std::stoi(std::getenv("QUANT_TRADER_CHILD_PORT")));
    w.start();
    const pid_t parent = ::getppid();
    while (::getppid() == parent)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
}
inline pid_t start_live_child(const char* test, const LiveWorld& w) {
    ::setenv("QUANT_TRADER_CHILD_PORT", std::to_string(w.port).c_str(), 1);
    return start_child(std::string("LiveChild.") + test, w.root);
}
inline void kill_child(pid_t pid) {
    int status = 0;
    ASSERT_EQ(::kill(pid, SIGKILL), 0);
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << status;
}

} // namespace quant::trader::test

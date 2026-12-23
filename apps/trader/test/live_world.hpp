#pragma once

// 真网关的端到端测试：交易进程的线程、真的网关、真的 .wasm、一个实盘账户，只有交易所是本机假的。
//
// 真网关自己看系统时间，所以这里的时钟是真的，不能一步步拨。假交易所跑在测试线程上，
// 等一件事发生都用 until：它一边转交易所的事件循环、推行情，一边看条件，不睡固定时间。
// pump（固定时长）只用在两种地方：证明这段时间里什么都没有发生；让一件事慢到超过某个时限。
// 要等「下一根收盘线」时，把交易所的钟拨到快要整分钟（或整点），不用真等一分钟。

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <csignal>
#include <sys/wait.h>

#include <boost/asio/executor_work_guard.hpp>

#include "world.hpp"

namespace quant::trader::test {

struct LiveWorld : World {
    boost::asio::io_context io;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work{
        io.get_executor()};
    std::function<void()> feed = [] {}; // 推一轮行情，每 50 毫秒一次
    std::uint16_t port = 0;             // 假交易所的。子进程里没有假交易所，只有这个端口
    Trader::Factory factory;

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
        trader = std::make_unique<Trader>(load(), Clock{}, factory);
        trader->start();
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

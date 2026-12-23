// 练习项 X3：录币安 U 本位永续的增量深度，按官方流程维护本地盘口。不进交易决策，默认不跑。
//
//   depth_record --out <目录> --symbols BTCUSDT,ETHUSDT [--minutes 5] [--check-seconds 2]
//                [--weight-per-minute 1200] [--min-free-gb 10]
//   depth_record --out <目录> --all …      全部永续。要占掉这个 IP 一大块请求权重，还很费磁盘
//
// 每 10 秒往 stderr 打一行状态。退出码：0 正常结束，1 出错停下（磁盘不够、IP 被封……），2 参数不对。

#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>

#include "args.hpp"
#include "depth_recorder.hpp"

using namespace quant;
using namespace quant::mdbench;

namespace {

void print(const DepthStats& s) {
    std::fprintf(
        stderr,
        "连接 %d/%d，品种 %zu，同步着 %zu，排队 %zu，帧 %llu，看不懂 %llu，断序 %llu，"
        "重复 %llu，断线 %llu，快照 %llu（没接上 %llu），429 %llu，"
        "核对一致 %llu / 不一致 %llu / 没法比 %llu，比过 %llu 档%s%s\n",
        s.open, s.connections, s.symbols, s.usable, s.waiting,
        static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.bad_frames),
        static_cast<unsigned long long>(s.gaps), static_cast<unsigned long long>(s.duplicates),
        static_cast<unsigned long long>(s.disconnects),
        static_cast<unsigned long long>(s.snapshots),
        static_cast<unsigned long long>(s.snapshots_failed),
        static_cast<unsigned long long>(s.limited), static_cast<unsigned long long>(s.checks_ok),
        static_cast<unsigned long long>(s.checks_bad),
        static_cast<unsigned long long>(s.checks_skipped),
        static_cast<unsigned long long>(s.checked_levels),
        s.last_problem.empty() ? "" : "，最近的问题：", s.last_problem.c_str());
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    try {
        Args args(argc, argv, 1);
        DepthRecorderConfig config;
        config.out = args.text("--out", "");
        config.symbols = split(args.text("--symbols", ""));
        config.weight_per_minute = args.integer("--weight-per-minute", 1200, 60, 2400);
        config.min_free_bytes = args.integer("--min-free-gb", 10, 1, 100'000) << 30;
        config.check_every = std::chrono::seconds(args.integer("--check-seconds", 0, 0, 3600));
        const auto minutes = std::chrono::minutes(args.integer("--minutes", 0, 0, 1'000'000));
        const bool all = args.flag("--all");
        if (!args.rest().empty())
            throw std::invalid_argument("多余的参数 " + args.rest().front());
        if (all != config.symbols.empty())
            throw std::invalid_argument("--symbols 和 --all 要给一个，而且只给一个");

        boost::asio::io_context io;
        auto tls = net::make_tls_context();
        DepthRecorder recorder(io, tls, config);
        boost::asio::steady_timer status(io), end(io);
        boost::asio::signal_set signals(io, SIGINT, SIGTERM);
        const auto finish = [&] {
            recorder.stop();
            status.cancel();
            end.cancel();
            signals.cancel();
        };
        std::function<void()> report = [&] {
            status.expires_after(std::chrono::seconds(10));
            status.async_wait([&](boost::system::error_code ec) {
                if (ec)
                    return;
                print(recorder.stats());
                report();
            });
        };
        report();
        signals.async_wait([&](boost::system::error_code ec, int) {
            if (!ec)
                finish();
        });
        if (minutes.count() > 0) {
            end.expires_after(minutes);
            end.async_wait([&](boost::system::error_code ec) {
                if (!ec)
                    finish();
            });
        }
        io.run();
        print(recorder.stats());
        return 0;
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "停止录制：%s\n", e.what());
        return 1;
    }
}

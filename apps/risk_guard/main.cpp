// risk_guard --config config/guard.json
// risk_guard --config config/guard.json --check      只检查配置、凭证、存盘文件、流水文件，不联网，
//                                                    不留下任何文件。正式的守护开着时也能跑
// risk_guard --config config/guard.json --dry-run    真的查交易所，越线只写日志，不动手也不存盘
//
// 收到 SIGTERM 或 SIGINT 直接退出，不平仓。锁着的时候退出，再启动接着平。
// 退出码：0 正常，2 配置或启动条件不对（重启没有用），3 运行中出了没料到的错（要求重启）。

#include <csignal>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>

#include "guard.hpp"
#include "process.hpp"

using namespace quant;

int main(int argc, char** argv) {
    std::string path;
    bool check = false, dry_run = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            path = argv[++i];
        } else if (arg == "--check") {
            check = true;
        } else if (arg == "--dry-run") {
            dry_run = true;
        } else {
            std::fprintf(stderr, "不认识的参数 %s，用法见 apps/risk_guard/main.cpp 开头\n",
                         argv[i]);
            return 2;
        }
    }
    if (path.empty()) {
        std::fprintf(stderr, "缺少 --config\n");
        return 2;
    }

    std::signal(SIGPIPE, SIG_IGN); // 对方断开时写返回错误，不要整个进程死掉
    boost::asio::io_context io{1};
    try {
        guard::Config config = guard::load_config(path);
        guard::Marks marks = guard::load_marks(config.state_dir + "/state.json");
        if (check) {
            const std::size_t accounts = config.accounts.size();
            guard::try_venues(std::move(config));
            std::printf("配置没有问题，%zu 个账户\n", accounts);
            for (const auto& [id, m] : marks)
                if (m.tripped)
                    std::printf("账户 %u 锁着：%s\n", id, m.reason.c_str());
            return 0;
        }
        auto tls = net::make_tls_context();
        auto venues = guard::make_venues(io, tls, config);
        guard::Guard g(io, tls, std::move(config), std::move(venues), std::move(marks), dry_run);
        boost::asio::signal_set signals(io, SIGTERM, SIGINT);
        signals.async_wait([&](const boost::system::error_code&, int got) {
            app::log("main", "收到信号 " + std::to_string(got) + "，退出，不平仓");
            io.stop();
        });
        g.start();
        guard::run_or_exit(io);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "启动失败：%s\n", e.what());
        return 2;
    }
}

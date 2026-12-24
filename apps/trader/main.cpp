// trader --config config/trader.json
// trader --config config/trader.json --check
// trader --config config/trader.json --replay-core <state_dir>/core-<启动时刻>.rec
// trader --try-compile < strategy.wasm
//
// 收到 SIGTERM 或 SIGINT 干净退出：撤掉全部挂单，不平仓。要平仓先发 flatten 命令。
// 退出码：0 正常；2 配置或者启动条件不对，再起一次还是一样，systemd 不要反复拉
//        （RestartPreventExitStatus=2）；3 跑着跑着主动退出，要求重启。
//
// --check 只检查配置、凭证文件、存盘和策略目录，不联网，不改文件。没查出问题就打出场所、账户、
//        策略的清单，返回 0，否则 2。查不到的情况见 check.hpp。
// --replay-core 用同一个程序、同一份配置重放核心线程的输入日志，把每条命令和熔断事件打到标准输出，
// 再和当时的输出逐条比。退出码：0 一致，1 不一致，2 重放不了。
// --try-compile 是 trader 自己拉起来用的，见 trial_compile.hpp。人不用跑。

#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

#include "check.hpp"
#include "core_engine.hpp"
#include "quant/core/clock.hpp"
#include "trader.hpp"
#include "trial_compile.hpp"

using namespace quant::trader;

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--try-compile") == 0)
        return TrialCompile::run();
    std::string config, rec;
    bool check_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--check") == 0) {
            check_only = true;
            continue;
        }
        std::string* to = std::strcmp(argv[i], "--config") == 0        ? &config
                          : std::strcmp(argv[i], "--replay-core") == 0 ? &rec
                                                                       : nullptr;
        if (!to || i + 1 >= argc) {
            std::fprintf(stderr, "不认识或者不成对的参数 %s，用法见 apps/trader/main.cpp 开头\n",
                         argv[i]);
            return 2;
        }
        *to = argv[++i];
    }
    if (config.empty()) {
        std::fprintf(stderr, "缺少 --config\n");
        return 2;
    }
    if (check_only) {
        try {
            std::fputs(check(load_config(config), quant::core::utc_now_ns()).c_str(), stdout);
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "检查没通过：%s\n", e.what());
            return 2;
        }
    }
    if (!rec.empty()) {
        try {
            const ReplayResult r = replay_core(load_config(config), rec, build_hash());
            std::fputs(r.output.c_str(), stdout);
            std::fprintf(stderr, "重放 %llu 条输入，%llu 条命令\n",
                         static_cast<unsigned long long>(r.messages),
                         static_cast<unsigned long long>(r.commands));
            if (r.tail_bytes > 0)
                std::fprintf(stderr, "输入日志末尾有写了一半的 %llu 字节，没有重放\n",
                             static_cast<unsigned long long>(r.tail_bytes));
            if (r.missing_lines > 0)
                std::fprintf(stderr, "进程是被杀的，最后 %llu 行输出没来得及写\n",
                             static_cast<unsigned long long>(r.missing_lines));
            if (r.first_diff) {
                std::fprintf(stderr, "和当时的输出不一致，%s\n", r.first_diff->c_str());
                return 1;
            }
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "重放失败：%s\n", e.what());
            return 2;
        }
    }

    // 信号只在这里等。先挡住再起线程，子线程会继承，谁都不会被打断
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    std::signal(SIGPIPE, SIG_IGN); // 对方断开时 write 返回错误，不要整个进程死掉
    try {
        Trader trader(load_config(config));
        trader.start();
        int got = 0;
        sigwait(&signals, &got);
        log("main", std::string("收到信号 ") + std::to_string(got) + "，开始退出");
        trader.stop();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "启动失败：%s\n", e.what());
        return 2;
    }
}

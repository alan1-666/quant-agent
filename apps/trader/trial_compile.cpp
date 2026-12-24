#include "trial_compile.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.hpp"
#include "quant/wasm/strategy_module.hpp"

namespace quant::trader {

namespace {
// 种子策略 64 KB，编 0.04 秒。通过以后还要在策略线程上编一遍，所以这里的上限也是那边会卡多久，
// 要明显小于看门狗的 5 秒
constexpr rlim_t kCpuSeconds = 2;
[[maybe_unused]] constexpr rlim_t kMemoryBytes = rlim_t{1} << 30;
constexpr std::int64_t kWaitNs = 30 * kSecondNs;

void must(int error, const char* what) {
    if (error != 0)
        throw std::system_error(error, std::system_category(), what);
}
} // namespace

TrialCompile::TrialCompile(const std::string& program, std::span<const std::uint8_t> wasm) {
    // 用没有名字的临时文件当它的标准输入，不用管道：管道要一边写一边等，对方先死了还会收到 SIGPIPE
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(std::tmpfile(), &std::fclose);
    if (!file || std::fwrite(wasm.data(), 1, wasm.size(), file.get()) != wasm.size() ||
        std::fflush(file.get()) != 0 || ::lseek(::fileno(file.get()), 0, SEEK_SET) != 0)
        must(errno, "试编模块：写不了临时文件");

    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    must(::posix_spawn_file_actions_init(&files), "试编模块");
    ::posix_spawnattr_init(&attr);
    ::posix_spawn_file_actions_adddup2(&files, ::fileno(file.get()), STDIN_FILENO);
    // 和交易所的连接、各种日志都不要带过去：它不该碰，而且它活着的时候连接关不干净
#ifdef __APPLE__
    ::posix_spawn_file_actions_addinherit_np(&files, STDERR_FILENO);
    ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#else
    ::posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
#endif
    std::string name = "trader", mode = "--try-compile";
    const std::array<char*, 3> argv{name.data(), mode.data(), nullptr};
    std::array<char*, 1> env{nullptr};
    const int error = ::posix_spawn(&pid_, program.c_str(), &files, &attr, argv.data(), env.data());
    ::posix_spawnattr_destroy(&attr);
    ::posix_spawn_file_actions_destroy(&files);
    if (error != 0)
        pid_ = -1;
    must(error, ("试编模块：拉不起 " + program).c_str());
    deadline_ns_ = core::mono_now_ns() + kWaitNs;
}

TrialCompile::~TrialCompile() {
    if (pid_ <= 0)
        return;
    ::kill(pid_, SIGKILL);
    while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
    }
}

std::optional<std::string> TrialCompile::result() {
    int status = 0;
    const pid_t got = ::waitpid(pid_, &status, WNOHANG);
    if (got == 0 || (got < 0 && errno == EINTR)) {
        if (core::mono_now_ns() > deadline_ns_)
            throw std::runtime_error("试编模块等了 " + std::to_string(kWaitNs / kSecondNs) +
                                     " 秒还没有结果，机器可能太忙，下一分钟再试");
        return std::nullopt;
    }
    if (got < 0)
        must(errno, "试编模块：等不到子进程");
    pid_ = -1;
    if (WIFSIGNALED(status))
        return "模块编译太慢或者太占内存（最多 " + std::to_string(kCpuSeconds) + " 秒、" +
               std::to_string(kMemoryBytes >> 20) + " MB），试编的进程被信号 " +
               std::to_string(WTERMSIG(status)) + " 结束";
    if (WEXITSTATUS(status) != 0)
        return "不是合法的 wasm 模块，原因见日志里 try-compile 那一行";
    return "";
}

std::string TrialCompile::wait() {
    for (;;) {
        if (auto why = result())
            return *std::move(why);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

int TrialCompile::run() {
    auto limit = [](int what, rlim_t most) {
        const rlimit r{.rlim_cur = most, .rlim_max = most};
        if (::setrlimit(what, &r) != 0)
            throw std::system_error(errno, std::system_category(), "定不了限额");
    };
    try {
        limit(RLIMIT_CORE, 0);
        limit(RLIMIT_CPU, kCpuSeconds);
        // 检查工具（asan、tsan）自己要预留几 TB 地址，限不了。Mac 认这个限额但不执行，只有 Linux
        // 上有用
#if defined(__linux__) && !defined(QUANT_SANITIZED)
        limit(RLIMIT_AS, kMemoryBytes);
#endif
        std::vector<std::uint8_t> wasm;
        std::array<std::uint8_t, 16384> buf{};
        for (ssize_t n = 0; (n = ::read(STDIN_FILENO, buf.data(), buf.size())) != 0;) {
            if (n < 0)
                throw std::system_error(errno, std::system_category(), "读不了标准输入");
            wasm.insert(wasm.end(), buf.begin(), buf.begin() + n);
        }
        wasm::check_compiles(wasm);
        return 0;
    } catch (const std::exception& e) {
        log("try-compile", e.what());
        return 1;
    }
}

} // namespace quant::trader

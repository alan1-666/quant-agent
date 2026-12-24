#pragma once

// 没有签名的策略模块，先在子进程里试编一遍。
//
// 编译器自己没有耗时和内存的上限：一个 1 MB 出头、完全合法的模块，本机实测编二十秒、占 7 GB。
// 模拟盘的模块不用签名，谁能写登记库谁就能放进来。直接在策略线程上编，心跳一停，看门狗就把整个进程
// 杀掉，实盘的仓位跟着没人管，重启以后又是同一个模块。
//
// 所以把 trader 自己再拉起来一份（trader --try-compile），由系统限住它的 CPU 时间和内存，只编译、
// 不运行。编得过，再在本进程里编，这时已经知道要花多久。没有把编好的机器码传回来：那等于让子进程的
// 输出直接在本进程里执行。
//
// 它只管编译。模块自己的代码，加载时、调用时跑多久，由 wasm::Limits::wall_ms 限（strategies.hpp 的
// limits_for）。

#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include <sys/types.h>

namespace quant::trader {

class TrialCompile {
public:
    // program 是 trader 程序的路径。拉不起来抛 std::system_error。
    TrialCompile(const std::string& program, std::span<const std::uint8_t> wasm);
    ~TrialCompile(); // 还没编完就杀掉
    TrialCompile(const TrialCompile&) = delete;
    TrialCompile& operator=(const TrialCompile&) = delete;

    // 还没编完返回空，不等。编完了返回为什么不行，空串表示通过。
    // 迟迟没有结果（机器太忙，不一定是模块的错）抛 std::runtime_error。
    std::optional<std::string> result();
    std::string wait(); // 等到有结果

    // 子进程里跑的就是它：给自己定好限额，从标准输入读模块，编一遍。返回退出码。
    static int run();

private:
    pid_t pid_ = -1;
    std::int64_t deadline_ns_ = 0;
};

} // namespace quant::trader

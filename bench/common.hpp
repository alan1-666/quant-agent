#pragma once

// 几个基准共用的：绑核、CPU 时间、录下来的帧放在哪。

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>

#include <sys/resource.h>

#include "quant/core/idle.hpp"

// Linux 上想绑核：QUANT_BENCH_CPUS=2,3（生产方,消费方）。只有两个线程的 X1、X2 用它，单线程的几个由
// run.sh 用 taskset 整个绑住。每个线程都要自己调一次：
// 新线程会继承创建它的线程的绑核，不重新绑就会和生产方挤在一个核上。
inline void pin_if_asked(bool producer) {
    const char* cpus = std::getenv("QUANT_BENCH_CPUS");
    int p = 0, c = 0;
    if (cpus == nullptr)
        return;
    if (std::sscanf(cpus, "%d,%d", &p, &c) != 2 ||
        !quant::core::pin_this_thread(producer ? p : c)) {
        std::fprintf(stderr, "绑核失败：QUANT_BENCH_CPUS=%s\n", cpus);
        std::exit(1);
    }
}

inline std::int64_t thread_cpu_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

// 整个进程到现在被换下 CPU 的次数：睡觉、等锁、时间片用完。Mac 把前两种也记在「被动」里
// （睡 100 次，主动加 0、被动加 100），所以只能看总数。
inline std::int64_t context_switches() {
    rusage u{};
    ::getrusage(RUSAGE_SELF, &u);
    return u.ru_nvcsw + u.ru_nivcsw;
}
// 整个进程到现在用掉的 CPU 时间。
inline std::int64_t process_cpu_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

// 帧从哪读。默认是仓库里的小夹具；想换成自己录的大文件，QUANT_BENCH_DIR 指向一个目录，
// 里面放同名的 refdata.json、binance_um.rec、hyperliquid.rec、uniswap_v3_arb.rec、depth.rec。
#ifdef QUANT_MDBENCH_FIXTURES
inline std::filesystem::path bench_file(const char* name) {
    const char* dir = std::getenv("QUANT_BENCH_DIR");
    return std::filesystem::path(dir ? dir : QUANT_MDBENCH_FIXTURES) / name;
}
#endif

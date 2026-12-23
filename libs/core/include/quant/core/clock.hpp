#pragma once

// 取时间只用这两个函数。逻辑代码不直接调它们，时间由线程循环取好、当参数传进去，这样才能重放。

#include <chrono>
#include <cstdint>

namespace quant::core {

// UTC 纳秒。写进消息和文件用。会被校时往前往后拨，不能用来算耗时。
// Mac 上精度只到微秒。
inline std::int64_t utc_now_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

// 单调纳秒。只用来算耗时：起点没有意义，进程之间也不能比。
inline std::int64_t mono_now_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace quant::core

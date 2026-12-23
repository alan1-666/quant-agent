#pragma once

// 内部头：重连要等多久。

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace quant::net {

// 上限是 min × 2^failures，封顶 max；在上限的一半到上限之间按 random 取一个。
// 至少留一半，是为了不会随机出 0、立刻猛连。
inline std::chrono::nanoseconds backoff_delay(std::chrono::nanoseconds min,
                                              std::chrono::nanoseconds max, unsigned failures,
                                              std::uint64_t random) {
    std::int64_t top = std::min(min, max).count();
    for (; failures > 0 && top < max.count(); --failures)
        top = top > max.count() / 2 ? max.count() : top * 2;
    const std::int64_t half = top / 2;
    const auto extra = random % (static_cast<std::uint64_t>(top - half) + 1);
    return std::chrono::nanoseconds(half + static_cast<std::int64_t>(extra));
}

} // namespace quant::net

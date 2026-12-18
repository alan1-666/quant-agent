#pragma once

// 构建约定的编译期检查。任何包含 core 的代码都会带上它们。

#include <bit>

#if __cplusplus < 202002L
#error "需要 C++20"
#endif

namespace quant::core {

// 定点数和时间戳都用 64 位整数（架构文档 §2.2）。
static_assert(sizeof(long long) == 8);

// 消息结构体按字节原样写盘，只支持小端机器。
static_assert(std::endian::native == std::endian::little);

} // namespace quant::core

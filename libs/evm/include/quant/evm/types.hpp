#pragma once

// 字节串、256 位整数、地址。这个库里的整数只需要搬运和转换，不做算术，所以不引大整数库；
// 要算术（比如算最少买到数量）请在外面用 bigint 算好，再用 from_dec 或 from_bytes 转进来。
//
// 出错的约定（整个库一样）：格式不对抛 std::invalid_argument，数值放不下抛 std::overflow_error。
// 没有「尽量解析」这种结果：签名的内容错一位就是另一笔交易。

#include <array>
#include <compare>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace quant::evm {

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

// 小写，带 0x。
std::string to_hex(ByteView bytes);
// 有没有 0x 都行，必须是偶数位。报错信息里不带原文：它可能是私钥。
Bytes from_hex(std::string_view text);

// 32 字节，大端。以太坊里哈希、无符号整数、ABI 的一个「字」都是这个形状，共用一个类型。
struct U256 {
    std::array<std::uint8_t, 32> be{};

    // 任何内置整数。负数会报错，不会绕成一个天文数字。
    template <class T> static U256 of(T v) {
        static_assert(!std::is_floating_point_v<T>, "只接受整数");
        if constexpr (T(-1) < T(0))
            if (v < T(0))
                throw std::overflow_error("负数不能当无符号整数用");
        return from_u128(static_cast<unsigned __int128>(v));
    }
    static U256 from_i128(__int128 v); // 补码，对应 ABI 的 int256
    static U256 from_dec(std::string_view digits);
    static U256 from_hex(std::string_view text); // JSON-RPC 的写法：必须带 0x，1 到 64 位
    static U256 from_bytes(ByteView exactly_32);

    std::string dec() const;
    std::string hex() const { return to_hex(be); } // 固定 64 位
    // 放不下就抛 std::overflow_error。
    std::uint64_t to_u64() const;
    unsigned __int128 to_u128() const;
    __int128 to_i128() const; // 按补码读

    // 大端字节的字典序就是数值大小（按无符号）。
    friend auto operator<=>(const U256&, const U256&) = default;

private:
    static U256 from_u128(unsigned __int128 v);
};

struct Address {
    std::array<std::uint8_t, 20> bytes{};

    // 0x 加 40 位。大小写混写时必须符合 EIP-55 的校验和；全小写、全大写没有带校验信息，照收。
    static Address parse(std::string_view text);
    static Address from_word(const U256& word); // 高 12 字节必须是 0

    std::string str() const; // 带 EIP-55 校验和。要全小写用 to_hex(bytes)
    U256 word() const;       // 左边补 0 到 32 字节

    friend auto operator<=>(const Address&, const Address&) = default;
};

} // namespace quant::evm

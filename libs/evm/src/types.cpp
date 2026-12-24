#include "quant/evm/types.hpp"

#include <algorithm>
#include <cstddef>

#include "quant/evm/keccak.hpp"

namespace quant::evm {
namespace {

// 不是十六进制数字时返回 -1。
int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

} // namespace

std::string to_hex(ByteView bytes) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(2 + bytes.size() * 2);
    for (std::uint8_t b : bytes) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

Bytes from_hex(std::string_view text) {
    if (text.starts_with("0x"))
        text.remove_prefix(2);
    if (text.size() % 2 != 0)
        throw std::invalid_argument("十六进制串的位数是奇数");
    // 先整串检查再分配内存：私钥写错一位时，不会有半截私钥留在释放掉的内存里。
    if (!std::ranges::all_of(text, [](char c) { return hex_digit(c) >= 0; }))
        throw std::invalid_argument("十六进制串里有别的字符");
    Bytes out(text.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] =
            static_cast<std::uint8_t>(hex_digit(text[2 * i]) << 4 | hex_digit(text[2 * i + 1]));
    return out;
}

U256 U256::from_u128(unsigned __int128 v) {
    U256 out;
    for (std::size_t i = 32; i-- > 16; v >>= 8)
        out.be[i] = static_cast<std::uint8_t>(v);
    return out;
}

U256 U256::from_i128(__int128 v) {
    U256 out = from_u128(static_cast<unsigned __int128>(v));
    if (v < 0)
        std::fill_n(out.be.begin(), 16, std::uint8_t{0xff});
    return out;
}

U256 U256::from_dec(std::string_view digits) {
    if (digits.empty())
        throw std::invalid_argument("十进制整数是空的");
    U256 out;
    for (char c : digits) {
        if (c < '0' || c > '9')
            throw std::invalid_argument("十进制整数里有别的字符");
        unsigned carry = static_cast<unsigned>(c - '0');
        for (std::size_t i = 32; i-- > 0; carry >>= 8) {
            carry += out.be[i] * 10u;
            out.be[i] = static_cast<std::uint8_t>(carry);
        }
        if (carry != 0)
            throw std::overflow_error("整数超过 256 位");
    }
    return out;
}

U256 U256::from_hex(std::string_view text) {
    if (!text.starts_with("0x") || text.size() < 3)
        throw std::invalid_argument("十六进制整数要以 0x 开头，后面至少一位");
    text.remove_prefix(2);
    if (text.size() > 64)
        throw std::overflow_error("整数超过 256 位");
    std::string padded(64 - text.size(), '0');
    padded += text;
    return from_bytes(evm::from_hex(padded));
}

U256 U256::from_bytes(ByteView exactly_32) {
    U256 out;
    if (exactly_32.size() != out.be.size())
        throw std::invalid_argument("需要正好 32 字节");
    std::ranges::copy(exactly_32, out.be.begin());
    return out;
}

std::string U256::dec() const {
    std::array<std::uint8_t, 32> v = be;
    std::string out;
    do { // 反复除以 10，余数从低位到高位
        unsigned rem = 0;
        for (std::uint8_t& b : v) {
            rem = rem << 8 | b;
            b = static_cast<std::uint8_t>(rem / 10);
            rem %= 10;
        }
        out += static_cast<char>('0' + rem);
    } while (std::ranges::any_of(v, [](std::uint8_t b) { return b != 0; }));
    std::ranges::reverse(out);
    return out;
}

std::uint64_t U256::to_u64() const {
    unsigned __int128 v = to_u128();
    if (v >> 64 != 0)
        throw std::overflow_error("整数超过 64 位");
    return static_cast<std::uint64_t>(v);
}

unsigned __int128 U256::to_u128() const {
    if (std::any_of(be.begin(), be.begin() + 16, [](std::uint8_t b) { return b != 0; }))
        throw std::overflow_error("整数超过 128 位");
    unsigned __int128 v = 0;
    for (std::size_t i = 16; i < 32; ++i)
        v = v << 8 | be[i];
    return v;
}

__int128 U256::to_i128() const {
    // 高 128 位必须全是符号位的重复，否则截断后数值就变了。
    std::uint8_t sign = be[16] & 0x80 ? 0xff : 0;
    if (std::any_of(be.begin(), be.begin() + 16, [&](std::uint8_t b) { return b != sign; }))
        throw std::overflow_error("有符号整数超过 128 位");
    unsigned __int128 v = 0;
    for (std::size_t i = 16; i < 32; ++i)
        v = v << 8 | be[i];
    return static_cast<__int128>(v);
}

Address Address::parse(std::string_view text) {
    if (!text.starts_with("0x") || text.size() != 42)
        throw std::invalid_argument("地址要写成 0x 加 40 位十六进制");
    Address out;
    std::ranges::copy(from_hex(text), out.bytes.begin());
    std::string_view digits = text.substr(2);
    bool lower = std::ranges::any_of(digits, [](char c) { return c >= 'a' && c <= 'f'; });
    bool upper = std::ranges::any_of(digits, [](char c) { return c >= 'A' && c <= 'F'; });
    if (lower && upper && out.str() != text)
        throw std::invalid_argument("地址的校验和不对，可能抄错了一位：" + std::string(text));
    return out;
}

Address Address::from_word(const U256& word) {
    if (std::any_of(word.be.begin(), word.be.begin() + 12, [](std::uint8_t b) { return b != 0; }))
        throw std::overflow_error("这个字不是地址：高 12 字节不是 0");
    Address out;
    std::copy(word.be.begin() + 12, word.be.end(), out.bytes.begin());
    return out;
}

// EIP-55：对小写地址（不带 0x）的文本求哈希，哈希的第 i 个十六进制位不小于 8，第 i 个字母就大写。
std::string Address::str() const {
    std::string out = to_hex(bytes);
    U256 hash = keccak256(std::string_view(out).substr(2));
    for (std::size_t i = 0; i < 40; ++i) {
        int nibble = i % 2 == 0 ? hash.be[i / 2] >> 4 : hash.be[i / 2] & 15;
        char& c = out[i + 2];
        if (nibble >= 8 && c >= 'a')
            c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

U256 Address::word() const {
    U256 out;
    std::ranges::copy(bytes, out.be.begin() + 12);
    return out;
}

} // namespace quant::evm

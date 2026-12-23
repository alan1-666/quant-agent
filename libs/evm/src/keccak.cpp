#include "quant/evm/keccak.hpp"

#include <bit>
#include <cstddef>

namespace quant::evm {
namespace {

constexpr std::size_t kRate = 136; // 每块字节数：1600 位的状态减去 2 × 256 位的容量

constexpr std::uint64_t kRound[24] = {
    0x0000000000000001, 0x0000000000008082, 0x800000000000808a, 0x8000000080008000,
    0x000000000000808b, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
    0x000000000000008a, 0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
    0x000000008000808b, 0x800000000000008b, 0x8000000000008089, 0x8000000000008003,
    0x8000000000008002, 0x8000000000000080, 0x000000000000800a, 0x800000008000000a,
    0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008};

// ρ 和 π 合在一起走：从第 1 个字出发，依次搬到 kLane[i]，循环左移 kRot[i] 位。
constexpr int kRot[24] = {1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
                          27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44};
constexpr int kLane[24] = {10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
                           15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1};

using State = std::array<std::uint64_t, 25>;

void permute(State& a) {
    for (std::uint64_t round : kRound) {
        std::uint64_t c[5];
        for (int x = 0; x < 5; ++x) // θ
            c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
        for (int x = 0; x < 5; ++x) {
            std::uint64_t d = c[(x + 4) % 5] ^ std::rotl(c[(x + 1) % 5], 1);
            for (int y = 0; y < 25; y += 5)
                a[x + y] ^= d;
        }
        std::uint64_t moving = a[1]; // ρ、π
        for (int i = 0; i < 24; ++i) {
            std::uint64_t next = a[kLane[i]];
            a[kLane[i]] = std::rotl(moving, kRot[i]);
            moving = next;
        }
        for (int y = 0; y < 25; y += 5) { // χ
            for (int x = 0; x < 5; ++x)
                c[x] = a[y + x];
            for (int x = 0; x < 5; ++x)
                a[y + x] = c[x] ^ (~c[(x + 1) % 5] & c[(x + 2) % 5]);
        }
        a[0] ^= round; // ι
    }
}

// 状态按小端存放。逐字节移位写，不依赖机器的字节序。
void xor_byte(State& a, std::size_t i, std::uint8_t b) {
    a[i / 8] ^= static_cast<std::uint64_t>(b) << (8 * (i % 8));
}

} // namespace

U256 keccak256(ByteView data) {
    State a{};
    std::size_t at = 0;
    for (std::uint8_t b : data) {
        xor_byte(a, at, b);
        if (++at == kRate) {
            permute(a);
            at = 0;
        }
    }
    // 填充：消息后面跟 0x01，块的最后一个字节或上 0x80。只差一个字节时两者落在同一处。
    xor_byte(a, at, 0x01);
    xor_byte(a, kRate - 1, 0x80);
    permute(a);
    U256 out;
    for (std::size_t i = 0; i < 32; ++i)
        out.be[i] = static_cast<std::uint8_t>(a[i / 8] >> (8 * (i % 8)));
    return out;
}

U256 keccak256(std::string_view text) {
    return keccak256(ByteView(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

} // namespace quant::evm

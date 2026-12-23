#pragma once

// secp256k1 的可恢复签名。曲线运算全部交给 libsecp256k1，这里只管私钥的保管和格式。
//
// 线程：PrivateKey 建好之后只读，可以在多个线程里同时 sign。

#include <cstdint>
#include <string_view>

#include "quant/evm/types.hpp"

namespace quant::evm {

struct Signature {
    U256 r, s;
    std::uint8_t y_parity{}; // 0 或 1，EIP-1559 交易用这个

    int v() const { return 27 + y_parity; } // 27 或 28，Hyperliquid 用这个
    static Signature from_vrs(std::uint64_t v, const U256& r, const U256& s); // v 两种写法都认

    friend bool operator==(const Signature&, const Signature&) = default;
};

// 私钥。不能复制，没有任何取出或打印的接口；析构和被移走时清零。
class PrivateKey {
public:
    explicit PrivateKey(ByteView exactly_32); // 0 和不小于曲线阶的值都拒绝
    static PrivateKey from_hex(std::string_view text);

    PrivateKey(PrivateKey&& other) noexcept;
    PrivateKey(const PrivateKey&) = delete;
    PrivateKey& operator=(const PrivateKey&) = delete;
    PrivateKey& operator=(PrivateKey&&) = delete;
    ~PrivateKey();

    const Address& address() const { return address_; }
    // 对 32 字节的哈希签名。随机数按 RFC 6979 由私钥和哈希算出，同样的输入签名总是相同；
    // s 总在下半区（EIP-2 要求）。对已经被移走的私钥调用会抛 std::logic_error。
    Signature sign(const U256& hash) const;

private:
    Address address_;
    std::array<std::uint8_t, 32> secret_{};
};

// 从签名恢复签名者的地址。格式不对、s 在上半区、恢复不出公钥都抛 std::invalid_argument。
// 注意：换一个哈希多半也能恢复出「某个」地址，一定要和预期的地址比较。
Address recover(const U256& hash, const Signature& sig);

} // namespace quant::evm

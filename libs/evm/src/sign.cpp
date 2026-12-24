#include "quant/evm/sign.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <secp256k1.h>
#include <secp256k1_recovery.h>

#include "quant/evm/keccak.hpp"

namespace quant::evm {
namespace {

// 清零用 OPENSSL_cleanse：普通的 memset 后面没人再读，编译器可以整个删掉。
struct Wipe {
    std::span<std::uint8_t> bytes;
    ~Wipe() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

// 全进程共用一个。建的时候做一次随机化（blinding），让计算过程的耗时和功耗与私钥脱钩；
// 之后只读，官方文档写明可以多线程同时用。进程退出时不销毁：别的静态对象可能还要签名。
const secp256k1_context* context() {
    static const secp256k1_context* const ctx = [] {
        std::array<std::uint8_t, 32> seed;
        Wipe wipe{seed};
        if (RAND_bytes(seed.data(), static_cast<int>(seed.size())) != 1)
            throw std::runtime_error("取不到安全随机数，不能初始化签名");
        secp256k1_context* c = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
        if (secp256k1_context_randomize(c, seed.data()) != 1) {
            secp256k1_context_destroy(c);
            throw std::runtime_error("签名上下文随机化失败");
        }
        return c;
    }();
    return ctx;
}

// 地址是公钥（不含开头的 0x04）哈希的后 20 字节。
Address address_of(const secp256k1_pubkey& pub) {
    std::array<std::uint8_t, 65> raw;
    std::size_t len = raw.size();
    secp256k1_ec_pubkey_serialize(context(), raw.data(), &len, &pub, SECP256K1_EC_UNCOMPRESSED);
    U256 hash = keccak256(ByteView(raw).subspan(1));
    Address out;
    std::copy(hash.be.begin() + 12, hash.be.end(), out.bytes.begin());
    return out;
}

} // namespace

Signature Signature::from_vrs(std::uint64_t v, const U256& r, const U256& s) {
    if (v == 27 || v == 28)
        v -= 27;
    if (v > 1)
        throw std::invalid_argument("签名的 v 只能是 0、1、27、28");
    return {r, s, static_cast<std::uint8_t>(v)};
}

PrivateKey::PrivateKey(ByteView exactly_32) {
    if (exactly_32.size() != secret_.size())
        throw std::invalid_argument("私钥要正好 32 字节");
    secp256k1_pubkey pub;
    // 0 或不小于曲线阶时返回 0。
    if (secp256k1_ec_pubkey_create(context(), &pub, exactly_32.data()) != 1)
        throw std::invalid_argument("私钥不在有效范围内");
    address_ = address_of(pub);
    // 最后才复制：构造函数中途抛异常时析构不会跑，那时还没有东西要清。
    std::ranges::copy(exactly_32, secret_.begin());
}

PrivateKey PrivateKey::from_hex(std::string_view text) {
    Bytes raw = evm::from_hex(text);
    Wipe wipe{raw};
    return PrivateKey(raw);
}

PrivateKey::PrivateKey(PrivateKey&& other) noexcept
    : address_(other.address_), secret_(other.secret_) {
    OPENSSL_cleanse(other.secret_.data(), other.secret_.size());
}

PrivateKey::~PrivateKey() {
    OPENSSL_cleanse(secret_.data(), secret_.size());
}

Signature PrivateKey::sign(const U256& hash) const {
    secp256k1_ecdsa_recoverable_signature raw;
    if (secp256k1_ecdsa_sign_recoverable(context(), &raw, hash.be.data(), secret_.data(), nullptr,
                                         nullptr) != 1)
        throw std::logic_error("签名失败：这个私钥对象已经被移走了");
    std::array<std::uint8_t, 64> rs;
    int recid = 0;
    secp256k1_ecdsa_recoverable_signature_serialize_compact(context(), rs.data(), &recid, &raw);
    // 2 和 3 表示 r 超过了曲线阶，概率约 2^-128，以太坊没有对应的写法。
    if (recid > 1)
        throw std::runtime_error("签名的恢复号超出 0 和 1");
    return {U256::from_bytes(ByteView(rs).first(32)), U256::from_bytes(ByteView(rs).last(32)),
            static_cast<std::uint8_t>(recid)};
}

Address recover(const U256& hash, const Signature& sig) {
    if (sig.y_parity > 1)
        throw std::invalid_argument("签名的 y_parity 只能是 0 或 1");
    std::array<std::uint8_t, 64> rs;
    std::ranges::copy(sig.r.be, rs.begin());
    std::ranges::copy(sig.s.be, rs.begin() + 32);
    secp256k1_ecdsa_recoverable_signature raw;
    if (secp256k1_ecdsa_recoverable_signature_parse_compact(context(), &raw, rs.data(),
                                                            sig.y_parity) != 1)
        throw std::invalid_argument("签名的 r 或 s 不小于曲线阶");
    // 同一个签名把 s 换成 n−s 也能通过数学验证，只认下半区的那个。
    secp256k1_ecdsa_signature plain;
    secp256k1_ecdsa_recoverable_signature_convert(context(), &plain, &raw);
    if (secp256k1_ecdsa_signature_normalize(context(), nullptr, &plain) == 1)
        throw std::invalid_argument("签名的 s 在上半区");
    secp256k1_pubkey pub;
    if (secp256k1_ecdsa_recover(context(), &pub, &raw, hash.be.data()) != 1)
        throw std::invalid_argument("从签名恢复不出公钥");
    return address_of(pub);
}

} // namespace quant::evm

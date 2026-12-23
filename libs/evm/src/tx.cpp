#include "quant/evm/tx.hpp"

#include <limits>
#include <stdexcept>

#include "quant/evm/keccak.hpp"
#include "quant/evm/rlp.hpp"

namespace quant::evm {
namespace {

std::vector<Bytes> fields(const Eip1559Tx& tx) {
    if (tx.chain_id == 0)
        throw std::invalid_argument("交易没有填链号");
    if (tx.nonce == std::numeric_limits<std::uint64_t>::max())
        throw std::invalid_argument("交易的 nonce 不合法"); // EIP-2681
    if (tx.to == Address{})
        throw std::invalid_argument("交易的收款地址是全 0");
    if (tx.max_priority_fee > tx.max_fee)
        throw std::invalid_argument("优先费高于每单位 gas 的总上限");
    return {rlp_uint(U256::of(tx.chain_id)),
            rlp_uint(U256::of(tx.nonce)),
            rlp_uint(tx.max_priority_fee),
            rlp_uint(tx.max_fee),
            rlp_uint(U256::of(tx.gas_limit)),
            rlp_bytes(tx.to.bytes),
            rlp_uint(tx.value),
            rlp_bytes(tx.data),
            rlp_list({})}; // access list
}

// 类型号 0x02 接 RLP 列表。
Bytes envelope(const std::vector<Bytes>& items) {
    Bytes out = rlp_list(items);
    out.insert(out.begin(), 0x02);
    return out;
}

} // namespace

U256 signing_hash(const Eip1559Tx& tx) {
    return keccak256(envelope(fields(tx)));
}

SignedTx sign(const Eip1559Tx& tx, const PrivateKey& key) {
    std::vector<Bytes> items = fields(tx);
    Signature sig = key.sign(keccak256(envelope(items)));
    items.push_back(rlp_uint(U256::of(sig.y_parity)));
    items.push_back(rlp_uint(sig.r)); // r、s 按整数编，前导 0 要去掉
    items.push_back(rlp_uint(sig.s));
    SignedTx out;
    out.raw = envelope(items);
    out.hash = keccak256(out.raw);
    return out;
}

} // namespace quant::evm

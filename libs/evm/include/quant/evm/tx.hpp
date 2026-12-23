#pragma once

// EIP-1559（类型 2）交易的签名。access list 固定为空：它只是用来省一点 gas，我们不需要。

#include <cstdint>

#include "quant/evm/sign.hpp"
#include "quant/evm/types.hpp"

namespace quant::evm {

struct Eip1559Tx {
    std::uint64_t chain_id{};
    std::uint64_t nonce{};
    U256 max_priority_fee; // wei，每单位 gas
    U256 max_fee;          // wei，每单位 gas
    std::uint64_t gas_limit{};
    Address to;
    U256 value; // wei
    Bytes data;
};

struct SignedTx {
    Bytes raw; // to_hex 之后就是 eth_sendRawTransaction 的参数
    U256 hash; // 交易哈希，发送之前就知道，查回执用
};

// 下面两个都先检查字段，明显是漏填的直接拒绝：链号为 0、nonce 为 2^64−1、收款地址全 0
// （我们不部署合约，转给它就是销毁）、优先费高于总上限。
U256 signing_hash(const Eip1559Tx& tx);
SignedTx sign(const Eip1559Tx& tx, const PrivateKey& key);

} // namespace quant::evm

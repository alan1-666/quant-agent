#pragma once

// 以太坊的 keccak256。它用的是 Keccak 参赛时的填充（0x01），不是后来 NIST 定稿的 SHA3-256（0x06），
// 所以 OpenSSL 的 sha3-256 算出来不一样，不能拿来用。

#include <string_view>

#include "quant/evm/types.hpp"

namespace quant::evm {

U256 keccak256(ByteView data);
U256 keccak256(std::string_view text);

} // namespace quant::evm

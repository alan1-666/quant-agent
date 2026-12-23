#pragma once

// RLP 编码。只有编码：我们只发交易，不解析别人的。
// 用法：rlp_list({rlp_uint(1), rlp_bytes(data), rlp_list({})})，列表的元素是已经编码好的。

#include "quant/evm/types.hpp"

namespace quant::evm {

Bytes rlp_bytes(ByteView data);
Bytes rlp_uint(const U256& value); // 去掉前导 0；0 编成空串
Bytes rlp_list(const std::vector<Bytes>& encoded_items);

} // namespace quant::evm

#pragma once

// 合约调用的参数编码和返回值、事件的解码。只支持静态类型（address、bool、uintN、intN、bytesN）
// 和由它们组成的 tuple：这时每个值正好占一个 32 字节的字，tuple 就是把字段依次排开。
// 动态类型（string、bytes、数组）出现在签名里会报错。
//
// 每个字都按签名里写的类型核对范围。比如 uint24 的手续费档位传了 2^24 会报错，
// 而不是编出一段合约那头会回滚的数据。

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

#include "quant/evm/types.hpp"

namespace quant::evm {

// 签名必须是规范写法：没有空格、没有参数名，uint 要写成 uint256。例：
//   approve(address,uint256)
//   exactInputSingle((address,address,uint24,address,uint256,uint256,uint160))
std::array<std::uint8_t, 4> selector(std::string_view signature);
U256 event_topic(std::string_view signature); // 事件日志的 topics[0]

// 选择子加参数。words 按 tuple 展开后的顺序给，个数必须对得上。
Bytes encode_call(std::string_view signature, const std::vector<U256>& words);

// 解返回值或事件的 data。types 写成 "(int256,int256,uint160)"，长度必须正好对上。
std::vector<U256> decode_words(std::string_view types, ByteView data);

} // namespace quant::evm

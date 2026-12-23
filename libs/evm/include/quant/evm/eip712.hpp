#pragma once

// EIP-712 结构化签名。不解析 JSON 形式的类型定义：调用方自己写出类型串，按顺序给字段。
// 每个字段是一个 32 字节的字：
//   整数、地址、bytes32   直接放（U256::of、Address::word）
//   string、bytes         放 keccak256(内容)
//   嵌套的结构体           放它自己的 hash_struct
//
// Hyperliquid 的下单签名：
//   hash_struct("Agent(string source,bytes32 connectionId)", {keccak256("a"), connection_id})

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "quant/evm/types.hpp"

namespace quant::evm {

// 我们用到的场所都是这四个字段，规范里可省略的写法和 salt 不支持。
struct Eip712Domain {
    std::string name;
    std::string version;
    std::uint64_t chain_id{};
    Address verifying_contract;
};

// type 是规范里的 encodeType 结果，引用到的结构体按字母序接在后面。字段个数必须对得上。
U256 hash_struct(std::string_view type, const std::vector<U256>& fields);
U256 domain_separator(const Eip712Domain& domain);
// 最后真正拿去签名的哈希。
U256 typed_data_hash(const U256& domain_separator, const U256& struct_hash);

} // namespace quant::evm

#include "quant/evm/eip712.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

#include "quant/evm/keccak.hpp"

namespace quant::evm {

U256 hash_struct(std::string_view type, const std::vector<U256>& fields) {
    std::size_t open = type.find('('), close = type.find(')');
    if (open == 0 || open == std::string_view::npos || close == std::string_view::npos ||
        close < open)
        throw std::invalid_argument("EIP-712 类型串不对：" + std::string(type));
    // 第一对括号里是主结构体自己的字段。少给或多给一个字段照样能算出哈希，只是对方验不过。
    std::string_view own = type.substr(open + 1, close - open - 1);
    std::size_t n = own.empty() ? 0 : static_cast<std::size_t>(std::ranges::count(own, ',')) + 1;
    if (n != fields.size())
        throw std::invalid_argument("EIP-712 类型 " + std::string(type) + " 有 " +
                                    std::to_string(n) + " 个字段，给了 " +
                                    std::to_string(fields.size()) + " 个");
    U256 type_hash = keccak256(type);
    Bytes data(type_hash.be.begin(), type_hash.be.end());
    data.reserve(32 * (n + 1));
    for (const U256& f : fields)
        data.insert(data.end(), f.be.begin(), f.be.end());
    return keccak256(data);
}

U256 domain_separator(const Eip712Domain& d) {
    return hash_struct(
        "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)",
        {keccak256(d.name), keccak256(d.version), U256::of(d.chain_id),
         d.verifying_contract.word()});
}

U256 typed_data_hash(const U256& domain_separator, const U256& struct_hash) {
    Bytes data{0x19, 0x01};
    data.insert(data.end(), domain_separator.be.begin(), domain_separator.be.end());
    data.insert(data.end(), struct_hash.be.begin(), struct_hash.be.end());
    return keccak256(data);
}

} // namespace quant::evm

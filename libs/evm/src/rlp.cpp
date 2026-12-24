#include "quant/evm/rlp.hpp"

#include <algorithm>
#include <cstddef>

namespace quant::evm {
namespace {

// 长度前缀。base：字节串 0x80，列表 0xc0。55 字节以内长度直接加在 base 上，
// 再长就先写「长度本身占几个字节」。
Bytes header(std::size_t len, std::uint8_t base) {
    if (len <= 55)
        return {static_cast<std::uint8_t>(base + len)};
    Bytes be;
    for (std::size_t v = len; v != 0; v >>= 8)
        be.insert(be.begin(), static_cast<std::uint8_t>(v));
    be.insert(be.begin(), static_cast<std::uint8_t>(base + 55 + be.size()));
    return be;
}

} // namespace

Bytes rlp_bytes(ByteView data) {
    if (data.size() == 1 && data[0] < 0x80) // 小于 0x80 的单个字节就是它自己
        return {data[0]};
    Bytes out = header(data.size(), 0x80);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

Bytes rlp_uint(const U256& value) {
    auto first = std::ranges::find_if(value.be, [](std::uint8_t b) { return b != 0; });
    return rlp_bytes(ByteView(first, value.be.end()));
}

Bytes rlp_list(const std::vector<Bytes>& encoded_items) {
    std::size_t len = 0;
    for (const Bytes& item : encoded_items)
        len += item.size();
    Bytes out = header(len, 0xc0);
    out.reserve(out.size() + len);
    for (const Bytes& item : encoded_items)
        out.insert(out.end(), item.begin(), item.end());
    return out;
}

} // namespace quant::evm

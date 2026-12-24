#include "quant/evm/abi.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <stdexcept>
#include <string>

#include "quant/evm/keccak.hpp"

namespace quant::evm {
namespace {

struct Type {
    char kind;         // u：无符号（含 address、bool）；i：有符号；b：定长字节
    std::size_t bytes; // 有效字节数；0 只给 bool 用，表示只能是 0 或 1
};

[[noreturn]] void bad(std::string_view signature, const std::string& why) {
    throw std::invalid_argument("ABI 签名 " + std::string(signature) + "：" + why);
}

Type parse_type(std::string_view name, std::string_view signature) {
    if (name == "address")
        return {'u', 20};
    if (name == "bool")
        return {'u', 0};
    for (std::string_view prefix : {"uint", "int", "bytes"}) {
        if (!name.starts_with(prefix))
            continue;
        std::string_view digits = name.substr(prefix.size());
        std::size_t n = 0;
        std::from_chars(digits.data(), digits.data() + digits.size(), n);
        // 数字转回去要和原文一样：挡住 uint、uint08、uint256[]。写错了算出来的选择子就是别的函数。
        if (std::to_string(n) != digits)
            break;
        bool raw = prefix == "bytes";
        if (!raw && n % 8 != 0)
            break;
        std::size_t bytes = raw ? n : n / 8;
        if (bytes < 1 || bytes > 32)
            break;
        return {raw ? 'b' : prefix.front(), bytes};
    }
    bad(signature, "不支持的类型 \"" + std::string(name) + "\"");
}

// 从 rest 开头的左括号读到配对的右括号，叶子类型依次放进 out。
void parse_tuple(std::string_view& rest, std::string_view signature, std::vector<Type>& out) {
    if (!rest.starts_with('('))
        bad(signature, "缺左括号");
    do {
        rest.remove_prefix(1); // 左括号或逗号
        if (rest.starts_with('(')) {
            parse_tuple(rest, signature, out);
        } else {
            std::string_view name = rest.substr(0, rest.find_first_of("(),"));
            out.push_back(parse_type(name, signature));
            rest.remove_prefix(name.size());
        }
    } while (rest.starts_with(','));
    if (!rest.starts_with(')'))
        bad(signature, "括号不配对或有多余的字符");
    rest.remove_prefix(1);
}

std::vector<Type> parse_types(std::string_view tuple, std::string_view signature) {
    std::vector<Type> out;
    if (tuple == "()")
        return out;
    parse_tuple(tuple, signature, out);
    if (!tuple.empty())
        bad(signature, "右括号后面还有内容");
    return out;
}

// name(...) 的参数类型。
std::vector<Type> parse_signature(std::string_view signature) {
    std::size_t open = std::min(signature.find('('), signature.size());
    std::string_view name = signature.substr(0, open);
    auto ok = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '$';
    };
    if (name.empty() || (name[0] >= '0' && name[0] <= '9') || !std::ranges::all_of(name, ok))
        bad(signature, "名字不对");
    return parse_types(signature.substr(open), signature);
}

// 这个字是不是该类型的合法编码：没用到的字节必须是补位的值。
bool fits(const U256& word, Type t) {
    if (t.kind == 'b') // 定长字节靠左，右边补 0
        return std::all_of(word.be.begin() + static_cast<std::ptrdiff_t>(t.bytes), word.be.end(),
                           [](std::uint8_t b) { return b == 0; });
    if (t.bytes == 0)
        return word <= U256::of(1);
    std::size_t pad = 32 - t.bytes;
    std::uint8_t fill = t.kind == 'i' && (word.be[pad] & 0x80) ? 0xff : 0;
    return std::all_of(word.be.begin(), word.be.begin() + static_cast<std::ptrdiff_t>(pad),
                       [&](std::uint8_t b) { return b == fill; });
}

void check(const std::vector<Type>& types, const std::vector<U256>& words,
           std::string_view signature) {
    if (types.size() != words.size())
        bad(signature, "要 " + std::to_string(types.size()) + " 个值，给了 " +
                           std::to_string(words.size()) + " 个");
    for (std::size_t i = 0; i < types.size(); ++i)
        if (!fits(words[i], types[i]))
            throw std::overflow_error("ABI 签名 " + std::string(signature) + "：第 " +
                                      std::to_string(i + 1) + " 个值超出类型的范围");
}

} // namespace

std::array<std::uint8_t, 4> selector(std::string_view signature) {
    U256 hash = event_topic(signature);
    return {hash.be[0], hash.be[1], hash.be[2], hash.be[3]};
}

U256 event_topic(std::string_view signature) {
    parse_signature(signature); // 只为了挡住写错的签名
    return keccak256(signature);
}

Bytes encode_call(std::string_view signature, const std::vector<U256>& words) {
    check(parse_signature(signature), words, signature);
    auto head = selector(signature);
    Bytes out(head.begin(), head.end());
    out.reserve(4 + 32 * words.size());
    for (const U256& w : words)
        out.insert(out.end(), w.be.begin(), w.be.end());
    return out;
}

std::vector<U256> decode_words(std::string_view types, ByteView data) {
    std::vector<Type> parsed = parse_types(types, types);
    if (data.size() != 32 * parsed.size())
        throw std::invalid_argument("ABI 数据 " + std::string(types) + " 应该是 " +
                                    std::to_string(32 * parsed.size()) + " 字节，实际 " +
                                    std::to_string(data.size()));
    std::vector<U256> out;
    out.reserve(parsed.size());
    for (std::size_t i = 0; i < parsed.size(); ++i)
        out.push_back(U256::from_bytes(data.subspan(32 * i, 32)));
    check(parsed, out, types);
    return out;
}

} // namespace quant::evm

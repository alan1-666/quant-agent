// 官方和公认的测试向量，每一组都注明出处。随机对照在 diff_test.cpp。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "quant/evm/abi.hpp"
#include "quant/evm/eip712.hpp"
#include "quant/evm/keccak.hpp"
#include "quant/evm/rlp.hpp"
#include "quant/evm/sign.hpp"
#include "quant/evm/tx.hpp"

using namespace quant::evm;

namespace {

ByteView view(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}
Bytes rlp_text(std::string_view s) {
    return rlp_bytes(view(s));
}
Bytes rlp_num(std::uint64_t v) {
    return rlp_uint(U256::of(v));
}

// 曲线的阶 n 和 (n−1)/2，SEC 2 标准 2.4.1 节。
constexpr const char* kOrder = "0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141";
constexpr const char* kHalf = "0x7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20a0";
constexpr const char* kHalfPlus1 =
    "0x7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20a1";

} // namespace

// ---- 整数和十六进制 ----

TEST(U256, ConvertsBothWays) {
    // 2^256−1 和 2^96 的十进制写法是公认的常数。
    const char* max =
        "115792089237316195423570985008687907853269984665640564039457584007913129639935";
    U256 top = U256::from_dec(max);
    EXPECT_EQ(top.hex(), "0x" + std::string(64, 'f'));
    EXPECT_EQ(top.dec(), max);
    EXPECT_EQ(U256::from_hex("0x1000000000000000000000000").dec(), "79228162514264337593543950336");
    EXPECT_EQ(U256{}.dec(), "0");
    EXPECT_EQ(U256::from_dec("0"), U256{});
    EXPECT_EQ(U256::from_hex("0x0"), U256{});
    EXPECT_EQ(U256::from_hex("0x1A"), U256::of(26));
    EXPECT_EQ(U256::of(std::numeric_limits<std::uint64_t>::max()).to_u64(),
              std::numeric_limits<std::uint64_t>::max());

    auto big = ~static_cast<unsigned __int128>(0);
    EXPECT_EQ(U256::of(big).dec(), "340282366920938463463374607431768211455");
    EXPECT_TRUE(U256::of(big).to_u128() == big);
    EXPECT_LT(U256::of(255), U256::of(256)); // 比较的是数值
}

TEST(U256, SignedUsesTwosComplement) {
    EXPECT_EQ(U256::from_i128(-1).hex(), "0x" + std::string(64, 'f'));
    auto lowest = static_cast<__int128>(static_cast<unsigned __int128>(1) << 127);
    for (__int128 v : {static_cast<__int128>(0), static_cast<__int128>(-203508), lowest,
                       static_cast<__int128>(~static_cast<unsigned __int128>(0) >> 1)})
        EXPECT_TRUE(U256::from_i128(v).to_i128() == v);
    // 2^127 当无符号没问题，当有符号就超了
    U256 over = U256::of(static_cast<unsigned __int128>(1) << 127);
    EXPECT_THROW(over.to_i128(), std::overflow_error);
}

TEST(U256, RejectsWhatDoesNotFit) {
    EXPECT_THROW(U256::of(-1), std::overflow_error);
    EXPECT_THROW(U256::of(std::int64_t{-5}), std::overflow_error);
    EXPECT_THROW(U256::from_dec("115792089237316195423570985008687907853269984665640564039457584007"
                                "913129639936"),
                 std::overflow_error); // 2^256
    EXPECT_THROW(U256::from_hex("0x1" + std::string(64, '0')), std::overflow_error);
    EXPECT_THROW(U256::from_hex("0x10000000000000000").to_u64(), std::overflow_error);
    EXPECT_THROW(U256::from_hex("0x1" + std::string(32, '0')).to_u128(), std::overflow_error);
    for (const char* s : {"", "-1", "+1", "1.5", "1e18", " 1", "0x10"})
        EXPECT_THROW(U256::from_dec(s), std::invalid_argument) << s;
    for (const char* s : {"", "0x", "10", "0xg0", "0X10", "0x-1"})
        EXPECT_THROW(U256::from_hex(s), std::invalid_argument) << s;
    EXPECT_THROW(U256::from_bytes(Bytes(31)), std::invalid_argument);
    EXPECT_THROW(U256::from_bytes(Bytes(33)), std::invalid_argument);
}

TEST(Hex, RejectsBadText) {
    EXPECT_EQ(from_hex("0x00Ff"), (Bytes{0, 255}));
    EXPECT_EQ(from_hex("0x"), Bytes{});
    for (const char* s : {"0x0", "abc", "0xzz", "0xgg", "0xGG", "0x 1", "0x0x00"})
        EXPECT_THROW(from_hex(s), std::invalid_argument) << s;
}

// ---- keccak ----

// Keccak 团队提交 SHA-3 竞赛时的公开向量 ShortMsgKAT_256.txt（原始填充），取自 pycryptodome 仓库的
// test_vectors/Hash/keccak。135、136、137 字节正好在一块（136 字节）的边界两边。
TEST(Keccak, KeccakTeamVectors) {
    EXPECT_EQ(keccak256("").hex(),
              "0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
    EXPECT_EQ(keccak256(from_hex("cc")).hex(),
              "0xeead6dbfc7340a56caedc044696a168870549a6a7f6f56961e84a54bd9970b8a");
    Bytes m135 = from_hex(
        "B771D5CEF5D1A41A93D15643D7181D2A2EF0A8E84D91812F20ED21F147BEF732BF3A60EF4067C3734B85BC8CD4"
        "71780F10DC9E8291B58339A677B960218F71E793F2797AEA349406512829065D37BB55EA796FA4F56FD8896B49"
        "B2CD19B43215AD967C712B24E5032D065232E02C127409D2ED4146B9D75D763D52DB98D949D3B0FED6A8052FB"
        "B");
    Bytes m136 = from_hex(
        "B32D95B0B9AAD2A8816DE6D06D1F86008505BD8C14124F6E9A163B5A2ADE55F835D0EC3880EF50700D3B25E42C"
        "C0AF050CCD1BE5E555B23087E04D7BF9813622780C7313A1954F8740B6EE2D3F71F768DD417F520482BD3A08D4"
        "F222B4EE9DBD015447B33507DD50F3AB4247C5DE9A8ABD62A8DECEA01E3B87C8B927F5B08BEB37674C6F8E380C"
        "04");
    Bytes m137 = from_hex(
        "04410E31082A47584B406F051398A6ABE74E4DA59BB6F85E6B49E8A1F7F2CA00DFBA5462C2CD2BFDE8B64FB21D"
        "70C083F11318B56A52D03B81CAC5EEC29EB31BD0078B6156786DA3D6D8C33098C5C47BB67AC64DB14165AF65B4"
        "4544D806DDE5F487D5373C7F9792C299E9686B7E5821E7C8E2458315B996B5677D926DAC57B3F22DA873C60101"
        "6A0D");
    ASSERT_EQ(m135.size(), 135u);
    ASSERT_EQ(m136.size(), 136u);
    ASSERT_EQ(m137.size(), 137u);
    EXPECT_EQ(keccak256(m135).hex(),
              "0xbd6f5492582a7c1b116304de28314df9fffe95b0da11af52fe9440a717a34859");
    EXPECT_EQ(keccak256(m136).hex(),
              "0xe717a7769448abbe5fef8187954a88ac56ded1d22e63940ab80d029585a21921");
    EXPECT_EQ(keccak256(m137).hex(),
              "0xa95d50b50b4545f0947441df74a1e9d74622eb3baa49c1bbfc3a0cce6619c1aa");
}

// 0 到 300 字节每个长度都算一遍，摘要接起来再求一次哈希。标准答案由 pycryptodome 3.24.1 算出。
TEST(Keccak, EveryLengthUpTo300) {
    Bytes all;
    for (std::size_t n = 0; n <= 300; ++n) {
        Bytes m(n);
        for (std::size_t i = 0; i < n; ++i)
            m[i] = static_cast<std::uint8_t>(7 * i + n);
        U256 h = keccak256(m);
        all.insert(all.end(), h.be.begin(), h.be.end());
    }
    EXPECT_EQ(keccak256(all).hex(),
              "0x1c239d59092031520cb4dbaef3b475b9e8a5cd5c2d72c95ba96ca3f60a26c0ad");
}

// ---- 地址 ----

// ERC-55 原文的全部例子。
TEST(Address, Erc55Vectors) {
    for (const char* s : {"0x52908400098527886E0F7030069857D2E4169EE7",
                          "0x8617E340B3D01FA5F11F306F4090FD50E238070D",
                          "0xde709f2102306220921060314715629080e2fb77",
                          "0x27b1fdb04752bbc536007a920d24acb045561c26",
                          "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAed",
                          "0xfB6916095ca1df60bB79Ce92cE3Ea74c37c5d359",
                          "0xdbF03B407c01E7cD3CBea99509d93f8DDDC8C6FB",
                          "0xD1220A0cf47c7B9Be7A2E6BA89F429762e7b9aDb"}) {
        Address a = Address::parse(s);
        EXPECT_EQ(a.str(), s);
        std::string lower = to_hex(a.bytes), upper = lower;
        std::ranges::transform(lower.begin() + 2, lower.end(), upper.begin() + 2,
                               [](char c) { return c >= 'a' ? c - 'a' + 'A' : c; });
        EXPECT_EQ(Address::parse(lower), a); // 全小写、全大写都不带校验和，也收
        EXPECT_EQ(Address::parse(upper), a);
        EXPECT_EQ(Address::from_word(a.word()), a);
    }
}

TEST(Address, RejectsBadText) {
    for (const char* s : {
             "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAeD",   // 最后一个字母大小写错
             "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAee",   // 抄错一位
             "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeA",     // 短一字节
             "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAed00", // 长一字节
             "5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAed",     // 没有 0x
             "0x5aAeb6053F3E94C9b9A09f33669435E7Ef1BeAeg",
             "",
         })
        EXPECT_THROW(Address::parse(s), std::invalid_argument) << s;
    // 位数是偶数、字符都合法，只有「0x 加正好 40 位」这一条能挡住；放过去会写到地址的 20 字节外面。
    EXPECT_THROW(Address::parse("0x" + std::string(38, '1')), std::invalid_argument);
    EXPECT_THROW(Address::parse("0x" + std::string(42, '1')), std::invalid_argument);
    EXPECT_THROW(Address::parse(std::string(42, '1')), std::invalid_argument);
    EXPECT_THROW(Address::from_word(U256::from_hex("0x1" + std::string(40, '0'))),
                 std::overflow_error);
}

// ---- RLP ----

// 以太坊官方测试仓库 ethereum/tests 的 RLPTests/rlptest.json，包含了以太坊 wiki 上的全部例子。
TEST(Rlp, EthereumTestsVectors) {
    auto hex = [](const Bytes& b) { return to_hex(b); };
    EXPECT_EQ(hex(rlp_text("")), "0x80");
    EXPECT_EQ(hex(rlp_bytes(Bytes{0x00})), "0x00"); // 字节 0 不是整数 0
    EXPECT_EQ(hex(rlp_bytes(Bytes{0x7f})), "0x7f");
    EXPECT_EQ(hex(rlp_bytes(Bytes{0x80})), "0x8180");
    EXPECT_EQ(hex(rlp_text("dog")), "0x83646f67");
    EXPECT_EQ(hex(rlp_num(0)), "0x80");
    EXPECT_EQ(hex(rlp_num(1)), "0x01");
    EXPECT_EQ(hex(rlp_num(15)), "0x0f"); // wiki
    EXPECT_EQ(hex(rlp_num(127)), "0x7f");
    EXPECT_EQ(hex(rlp_num(128)), "0x8180");
    EXPECT_EQ(hex(rlp_num(1000)), "0x8203e8");
    EXPECT_EQ(hex(rlp_num(1024)), "0x820400"); // wiki
    EXPECT_EQ(hex(rlp_num(100000)), "0x830186a0");
    EXPECT_EQ(hex(rlp_uint(U256::from_dec("83729609699884896815286331701780722"))),
              "0x8f102030405060708090a0b0c0d0e0f2");
    EXPECT_EQ(hex(rlp_uint(U256::from_dec(
                  "105315505618206987246253880190783558935785933862974822347068935681"))),
              "0x9c0100020003000400050006000700080009000a000b000c000d000e01");
    EXPECT_EQ(hex(rlp_list({})), "0xc0");
    EXPECT_EQ(hex(rlp_list({rlp_text("dog"), rlp_text("god"), rlp_text("cat")})),
              "0xcc83646f6783676f6483636174");
    EXPECT_EQ(hex(rlp_list({rlp_text("zw"), rlp_list({rlp_num(4)}), rlp_num(1)})),
              "0xc6827a77c10401");
    Bytes e = rlp_list({});
    EXPECT_EQ(hex(rlp_list({e, rlp_list({e}), rlp_list({e, rlp_list({e})})})),
              "0xc7c0c1c0c3c0c1c0");

    // 55 和 56 字节：长度前缀从一个字节变成两个。
    std::string lorem = "Lorem ipsum dolor sit amet, consectetur adipisicing elit";
    ASSERT_EQ(lorem.size(), 56u);
    EXPECT_EQ(hex(rlp_text(lorem)), "0xb838" + to_hex(view(lorem)).substr(2));
    lorem.pop_back();
    EXPECT_EQ(hex(rlp_text(lorem)), "0xb7" + to_hex(view(lorem)).substr(2));

    // 列表超过 255 字节：shortListMax1、longList1、longList2 三个例子的结构。
    Bytes three = rlp_list({rlp_text("asdf"), rlp_text("qwer"), rlp_text("zxcv")});
    EXPECT_EQ(hex(three), "0xcf84617364668471776572847a786376");
    EXPECT_TRUE(hex(rlp_list(std::vector<Bytes>(4, three))).starts_with("0xf840cf8461"));
    Bytes longest = rlp_list(std::vector<Bytes>(32, three));
    EXPECT_TRUE(hex(longest).starts_with("0xf90200cf8461"));
    EXPECT_EQ(longest.size(), 3u + 512u);
}

// ---- 签名和交易 ----

// EIP-155 原文的例子。老式交易我们不发，这里只借它核对 RLP、哈希和签名连起来的每一步。
TEST(Tx, Eip155Example) {
    PrivateKey key(Bytes(32, 0x46));
    std::vector<Bytes> items = {rlp_num(9),
                                rlp_num(20'000'000'000),
                                rlp_num(21000),
                                rlp_bytes(Bytes(20, 0x35)),
                                rlp_num(1'000'000'000'000'000'000),
                                rlp_bytes({})};
    std::vector<Bytes> unsigned_items = items;
    for (std::uint64_t v : {1, 0, 0}) // 链号 1
        unsigned_items.push_back(rlp_num(v));
    Bytes payload = rlp_list(unsigned_items);
    EXPECT_EQ(to_hex(payload), "0xec098504a817c800825208943535353535353535353535353535353535353535"
                               "880de0b6b3a764000080018080");
    U256 hash = keccak256(payload);
    EXPECT_EQ(hash.hex(), "0xdaf5a779ae972f972197303d7b574746c7ef83eadac0f2791ad23db92e4c8e53");
    Signature sig = key.sign(hash);
    items.push_back(rlp_num(static_cast<std::uint64_t>(1 * 2 + 35 + sig.y_parity)));
    items.push_back(rlp_uint(sig.r));
    items.push_back(rlp_uint(sig.s));
    EXPECT_EQ(to_hex(rlp_list(items)),
              "0xf86c098504a817c800825208943535353535353535353535353535353535353535880de0b6b3a76400"
              "008025a028ef61340bd939bc2195fe537567866003e1a15d3c71ff63e1590620aa636276a067cbe9d899"
              "7f761aecb703304b3800ccf555c9f3dc64214b297fb1966a3b6d83");
}

// eth-account 0.14.0 的 Account.sign_transaction 算出来的整笔原始交易。
TEST(Tx, Eip1559Raw) {
    PrivateKey key(Bytes(32, 0x46));
    Eip1559Tx tx;
    tx.chain_id = 1;
    tx.max_priority_fee = U256::of(1'000'000'000);
    tx.max_fee = U256::of(2'000'000'000);
    tx.gas_limit = 2'000'000;
    tx.to = Address::parse("0xF0109fC8DF283027b6285cc889F5aA624EaC1F55");
    tx.value = U256::of(1'000'000'000);
    SignedTx out = sign(tx, key);
    EXPECT_EQ(to_hex(out.raw),
              "0x02f86f0180843b9aca008477359400831e848094f0109fc8df283027b6285cc889f5aa624eac1f5584"
              "3b9aca0080c080a0ed72342465dda2a0ea67305734a4ac3e3fd3af85d0017a084edb18e5c67dbfe8a012"
              "a6b7b031ae58086214661a9f3c78480fd3e23672af47740471764369a0d6d1");
    EXPECT_EQ(out.hash.hex(), "0x7b9a070e9d56765cd99b75f6b9d8685eda51f8ff537bf22c28fd73c60e260f85");
}

TEST(Tx, RejectsFieldsLeftOut) {
    PrivateKey key(Bytes(32, 0x46));
    Eip1559Tx good;
    good.chain_id = 42161;
    good.to = Address::parse("0xF0109fC8DF283027b6285cc889F5aA624EaC1F55");
    EXPECT_NO_THROW(sign(good, key));
    auto rejects = [&](auto change) {
        Eip1559Tx tx = good;
        change(tx);
        EXPECT_THROW(sign(tx, key), std::invalid_argument);
        EXPECT_THROW(signing_hash(tx), std::invalid_argument);
    };
    rejects([](Eip1559Tx& t) { t.chain_id = 0; });
    rejects([](Eip1559Tx& t) { t.to = {}; });
    rejects([](Eip1559Tx& t) { t.nonce = ~std::uint64_t{0}; });
    rejects([](Eip1559Tx& t) { t.max_priority_fee = U256::of(1); });
}

TEST(PrivateKey, RangeAndAddress) {
    // 私钥 1 和 n−1 的地址由 eth-account 0.14.0 算出。
    U256 last = U256::from_hex(kOrder);
    --last.be[31];
    EXPECT_EQ(PrivateKey(U256::of(1).be).address().str(),
              "0x7E5F4552091A69125d5DfCb7b8C2659029395Bdf");
    EXPECT_EQ(PrivateKey(last.be).address().str(), "0x80C0dbf239224071c59dD8970ab9d542E3414aB2");
    EXPECT_THROW(PrivateKey(U256{}.be), std::invalid_argument);
    EXPECT_THROW(PrivateKey(U256::from_hex(kOrder).be), std::invalid_argument);
    EXPECT_THROW(PrivateKey(Bytes(32, 0xff)), std::invalid_argument);
    EXPECT_THROW(PrivateKey(Bytes(31, 1)), std::invalid_argument);
    EXPECT_THROW(PrivateKey(Bytes(33, 1)), std::invalid_argument);
    EXPECT_THROW(PrivateKey::from_hex("0x1"), std::invalid_argument);
    EXPECT_THROW(PrivateKey::from_hex(""), std::invalid_argument);
}

// 写错的私钥不能出现在报错信息里，那会进日志。
TEST(PrivateKey, ErrorDoesNotQuoteTheKey) {
    std::string text = std::string(63, '7') + "g";
    for (const std::string& bad : {text, std::string(66, '7'), std::string(63, '7')}) {
        try {
            PrivateKey::from_hex(bad);
            ADD_FAILURE() << "应该拒绝";
        } catch (const std::invalid_argument& e) {
            EXPECT_EQ(std::string(e.what()).find("777"), std::string::npos);
        }
    }
}

template <class T>
concept Printable = requires(std::ostream& os, const T& v) { os << v; };
static_assert(!std::is_copy_constructible_v<PrivateKey> && !std::is_copy_assignable_v<PrivateKey>);
static_assert(!std::is_convertible_v<Bytes, PrivateKey> && !Printable<PrivateKey>);

TEST(PrivateKey, WipedWhenMovedAndDestroyed) {
    Bytes secret(32, 0x46);
    alignas(PrivateKey) unsigned char room[sizeof(PrivateKey)];
    auto holds = [&] {
        return std::string_view(reinterpret_cast<const char*>(room), sizeof room)
                   .find(std::string(32, 0x46)) != std::string_view::npos;
    };
    auto* key = new (room) PrivateKey(secret);
    EXPECT_TRUE(holds()); // 先确认这个办法看得到私钥
    PrivateKey other(std::move(*key));
    EXPECT_FALSE(holds());
    EXPECT_THROW(key->sign(U256::of(1)), std::logic_error);
    std::destroy_at(key);

    key = new (room) PrivateKey(std::move(other));
    EXPECT_TRUE(holds());
    EXPECT_NO_THROW(key->sign(U256::of(1)));
    std::destroy_at(key);
    EXPECT_FALSE(holds());
}

TEST(PrivateKey, SignsFromManyThreads) {
    PrivateKey key(Bytes(32, 0x46));
    U256 hash = keccak256("x");
    Signature want = key.sign(hash);
    std::vector<Signature> got(4);
    {
        std::vector<std::jthread> threads;
        for (Signature& out : got)
            threads.emplace_back([&] {
                for (int i = 0; i < 50; ++i)
                    out = key.sign(hash);
            });
    }
    for (const Signature& s : got)
        EXPECT_EQ(s, want);
}

// ---- EIP-712 ----

// EIP-712 原文的 Mail 例子，中间每一步的值都来自规范附的 Example.js。
TEST(Eip712, MailExample) {
    U256 domain = domain_separator(
        {"Ether Mail", "1", 1, Address::parse("0xCcCCccccCCCCcCCCCCCcCcCccCcCCCcCcccccccC")});
    EXPECT_EQ(domain.hex(), "0xf2cee375fa42b42143804025fc449deafd50cc031ca257e0b194a650a912090f");
    std::string person_type = "Person(string name,address wallet)";
    std::string mail_type = "Mail(Person from,Person to,string contents)" + person_type;
    EXPECT_EQ(keccak256(mail_type).hex(),
              "0xa0cedeb2dc280ba39b857546d74f5549c3a1d7bdc2dd96bf881f76108e23dac2");
    U256 from = hash_struct(
        person_type,
        {keccak256("Cow"), Address::parse("0xCD2a3d9F938E13CD947Ec05AbC7FE734Df8DD826").word()});
    U256 to = hash_struct(
        person_type,
        {keccak256("Bob"), Address::parse("0xbBbBBBBbbBBBbbbBbbBbbbbBBbBbbbbBbBbbBBbB").word()});
    EXPECT_EQ(from.hex(), "0xfc71e5fa27ff56c350aa531bc129ebdf613b772b6604664f5d8dbe21b85eb0c8");
    EXPECT_EQ(to.hex(), "0xcd54f074a4af31b4411ff6a60c9719dbd559c221c8ac3492d9d872b041d703d1");
    U256 mail = hash_struct(mail_type, {from, to, keccak256("Hello, Bob!")});
    EXPECT_EQ(mail.hex(), "0xc52c0ee5d84264471806290a3f2c4cecfc5490626bf912d01f240d7a274b371e");
    U256 hash = typed_data_hash(domain, mail);
    EXPECT_EQ(hash.hex(), "0xbe609aee343fb3c4b28e1df9e632fca64fcfaede20f02e86244efddf30957bd2");

    PrivateKey cow(keccak256("cow").be); // 规范里就是这么取私钥的
    EXPECT_EQ(cow.address().str(), "0xCD2a3d9F938E13CD947Ec05AbC7FE734Df8DD826");
    Signature sig = cow.sign(hash);
    EXPECT_EQ(sig.v(), 28);
    EXPECT_EQ(sig.r.hex(), "0x4355c47d63924e8a72e509b65029052eb6c299d53a04e167c5775fd466751c9d");
    EXPECT_EQ(sig.s.hex(), "0x07299936d304c153f6443dfa05f40ff007d72911b6f72307f996231605b91562");
    EXPECT_EQ(recover(hash, sig), cow.address());
}

// 签名来自 Hyperliquid 官方 Python SDK 的 tests/signing_test.py（那里的 r、s 省略了前导 0）。
// SDK 没有直接写出 connectionId，它是 msgpack 之后的 keccak256，用 SDK 的 action_hash 算法得到；
// 这个值要是错了，签名不可能对上。msgpack 那一步归 Hyperliquid 网关，不在这个库里。
TEST(Eip712, HyperliquidAgentVectors) {
    PrivateKey key =
        PrivateKey::from_hex("0x0123456789012345678901234567890123456789012345678901234567890123");
    U256 domain = domain_separator({"Exchange", "1", 1337, {}});
    struct Case {
        const char *connection_id, *source, *r, *s;
        int v;
    };
    const char* dummy = "0xf528daee6a0bd11407b483cfcd9a48c56884180b70ee86f124053e5fc1bf4d57";
    const char* order = "0x884f2c32bb6dbdd65f6033e32fb28c0cb6f5b345db0f6471fd3366d85c9252c1";
    const char* vault = "0xde9e09a7a3da45cc694096d4bfdcd89bc1b892d05497c5ecc1f56c335945184c";
    for (const Case& c : {
             Case{dummy, "a", "0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                  "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27},
             Case{dummy, "b", "0x542af61ef1f429707e3c76c5293c80d01f74ef853e34b76efffcb57e574f9510",
                  "0x17b8b32f086e8cdede991f1e2c529f5dd5297cbe8128500e00cbaf766204a613", 28},
             Case{order, "a", "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e",
                  "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e", 28},
             Case{order, "b", "0x82b2ba28e76b3d761093aaded1b1cdad4960b3af30212b343fb2e6cdfa4e3d54",
                  "0x6b53878fc99d26047f4d7e8c90eb98955a109f44209163f52d8dc4278cbbd9f5", 27},
             Case{vault, "a", "0x3c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239",
                  "0x4d402be7396ce74fbba3795769cda45aec00dc3125a984f2a9f23177b190da2c", 28},
             Case{vault, "b", "0xe281d2fb5c6e25ca01601f878e4d69c965bb598b88fac58e475dd1f5e56c362b",
                  "0x7ddad27e9a238d045c035bc606349d075d5c5cd00a6cd1da23ab5c39d4ef0f60", 27},
         }) {
        U256 agent = hash_struct("Agent(string source,bytes32 connectionId)",
                                 {keccak256(c.source), U256::from_hex(c.connection_id)});
        Signature sig = key.sign(typed_data_hash(domain, agent));
        EXPECT_EQ(sig.r, U256::from_hex(c.r));
        EXPECT_EQ(sig.s, U256::from_hex(c.s));
        EXPECT_EQ(sig.v(), c.v);
    }
}

TEST(Eip712, RejectsWrongFieldCount) {
    std::string type = "Agent(string source,bytes32 connectionId)";
    EXPECT_THROW(hash_struct(type, {U256{}}), std::invalid_argument);
    EXPECT_THROW(hash_struct(type, {U256{}, U256{}, U256{}}), std::invalid_argument);
    for (const char* bad : {"", "Agent", "(uint256 a)", "Agent(uint256 a", ")Agent("})
        EXPECT_THROW(hash_struct(bad, {U256{}}), std::invalid_argument) << bad;
    EXPECT_THROW(hash_struct(")Agent(", {}), std::invalid_argument); // 个数对得上，只是括号反了
    EXPECT_NO_THROW(hash_struct("Empty()", {}));                     // 空括号是 0 个字段，不是 1 个
}

TEST(Recover, RejectsMalformedSignatures) {
    // 上面 Mail 例子的哈希和签名。
    U256 hash =
        U256::from_hex("0xbe609aee343fb3c4b28e1df9e632fca64fcfaede20f02e86244efddf30957bd2");
    U256 r = U256::from_hex("0x4355c47d63924e8a72e509b65029052eb6c299d53a04e167c5775fd466751c9d");
    U256 s = U256::from_hex("0x07299936d304c153f6443dfa05f40ff007d72911b6f72307f996231605b91562");
    Address cow = Address::parse("0xCD2a3d9F938E13CD947Ec05AbC7FE734Df8DD826");
    for (std::uint64_t v : {1, 28})
        EXPECT_EQ(recover(hash, Signature::from_vrs(v, r, s)), cow);
    for (std::uint64_t v : {0, 27})
        EXPECT_NE(recover(hash, Signature::from_vrs(v, r, s)), cow);
    for (std::uint64_t v : {2, 26, 29, 37, 283})
        EXPECT_THROW(Signature::from_vrs(v, r, s), std::invalid_argument) << v;
    EXPECT_THROW(recover(hash, {r, s, 2}), std::invalid_argument);
    // 4 以上不能漏给 libsecp256k1：它把这当成程序写错，直接终止进程。
    EXPECT_THROW(recover(hash, {r, s, 4}), std::invalid_argument);

    // (r, n−s, 另一个 v) 在数学上是同一个签名，要拒绝。
    U256 mirrored =
        U256::from_hex("0xf8d666c92cfb3eac09bbc205fa0bf00eb2d7b3d4f8517d33c63c3b76ca7d2bdf");
    EXPECT_THROW(recover(hash, {r, mirrored, 0}), std::invalid_argument);
    EXPECT_NO_THROW(recover(hash, {r, U256::from_hex(kHalf), 0}));
    EXPECT_THROW(recover(hash, {r, U256::from_hex(kHalfPlus1), 0}), std::invalid_argument);

    U256 n = U256::from_hex(kOrder);
    EXPECT_THROW(recover(hash, {n, s, 0}), std::invalid_argument);
    EXPECT_THROW(recover(hash, {r, n, 0}), std::invalid_argument);
    EXPECT_THROW(recover(hash, {U256{}, s, 0}), std::invalid_argument);
    EXPECT_THROW(recover(hash, {r, U256{}, 0}), std::invalid_argument);
}

// ---- ABI ----

// 选择子和事件主题是公开的常数：ERC-20 见 EIP-20 的各种浏览器，SwapRouter02 见 Arbiscan 上的合约，
// Swap 的主题和 research/chain/univ3.py 里拉日志用的是同一个。
TEST(Abi, KnownSelectors) {
    EXPECT_EQ(to_hex(selector("approve(address,uint256)")), "0x095ea7b3");
    EXPECT_EQ(to_hex(selector("allowance(address,address)")), "0xdd62ed3e");
    EXPECT_EQ(to_hex(selector("balanceOf(address)")), "0x70a08231");
    EXPECT_EQ(to_hex(selector("decimals()")), "0x313ce567");
    EXPECT_EQ(to_hex(selector("DOMAIN_SEPARATOR()")), "0x3644e515"); // EIP-2612，名字带下划线
    std::string single = "((address,address,uint24,address,uint256,uint256,uint160))";
    EXPECT_EQ(to_hex(selector("exactInputSingle" + single)), "0x04e45aaf");
    EXPECT_EQ(to_hex(selector("exactOutputSingle" + single)), "0x5023b4df");
    EXPECT_EQ(event_topic("Swap(address,address,int256,int256,uint160,uint128,int24)").hex(),
              "0xc42079f94a6350d7e6235f29174924f928cc2ac818eb64fed8004e115fbcca67");
}

// Arbitrum 上 WETH/USDC 0.05% 池的一条真实日志（区块 323787210，日志序号 51），取自官方公共节点。
// 期望值是索引器用 Python 独立解出来的，见 tests/chain/net_zero_swaps.json 的第一条。
TEST(Abi, DecodesRealSwapLog) {
    Bytes data = from_hex("0x0000000000000000000000000000000000000000000000003e19aee438eb0000"
                          "fffffffffffffffffffffffffffffffffffffffffffffffffffffffe7c86b061"
                          "000000000000000000000000000000000000000000027f7cbcb14d43f915ee75"
                          "00000000000000000000000000000000000000000000000005a65fe771ab82ab"
                          "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffce50c");
    std::vector<U256> w = decode_words("(int256,int256,uint160,uint128,int24)", data);
    EXPECT_TRUE(w[0].to_i128() == 4474800000000000000);
    EXPECT_TRUE(w[1].to_i128() == -6500732831);
    EXPECT_EQ(w[2].dec(), "3019893175552547621301877");
    EXPECT_EQ(w[3].dec(), "407118263972758187");
    EXPECT_TRUE(w[4].to_i128() == -203508);
    // indexed 的地址在 topics 里，一个主题就是一个字。
    U256 recipient =
        U256::from_hex("0x000000000000000000000000a4698b78b70addf1de25d38780272a4138109066");
    EXPECT_EQ(to_hex(Address::from_word(recipient).bytes),
              "0xa4698b78b70addf1de25d38780272a4138109066");

    // 少一个字节、多一个字、空的（对没有合约的地址发 eth_call 就会得到空）都不能当成结果。
    EXPECT_THROW(decode_words("(uint256)", Bytes(31)), std::invalid_argument);
    EXPECT_THROW(decode_words("(uint256)", Bytes(64)), std::invalid_argument);
    EXPECT_THROW(decode_words("(uint256)", {}), std::invalid_argument);
    EXPECT_THROW(decode_words("uint256)", Bytes(32)), std::invalid_argument); // 类型串缺左括号
}

TEST(Abi, RejectsValuesOutsideTheType) {
    // 编码和解码各有一次核对，每个例子两边都要过。解码那边收的是节点返回的数据，更不能信。
    auto fits = [](std::string type, const U256& w) {
        auto accepts = [](auto&& call) {
            try {
                call();
                return true;
            } catch (const std::overflow_error&) {
                return false;
            }
        };
        bool encodes = accepts([&] { encode_call("f(" + type + ")", {w}); });
        bool decodes = accepts([&] { decode_words("(" + type + ")", w.be); });
        EXPECT_EQ(encodes, decodes) << type << " " << w.hex();
        return encodes;
    };
    EXPECT_TRUE(fits("uint24", U256::of((1 << 24) - 1)));
    EXPECT_FALSE(fits("uint24", U256::of(1 << 24)));
    EXPECT_TRUE(fits("int24", U256::from_i128(-(1 << 23))));
    EXPECT_FALSE(fits("int24", U256::from_i128(-(1 << 23) - 1)));
    EXPECT_TRUE(fits("int24", U256::of((1 << 23) - 1)));
    EXPECT_FALSE(fits("int24", U256::of(1 << 23)));
    EXPECT_FALSE(fits("uint24", U256::from_i128(-1)));
    EXPECT_TRUE(fits("uint256", U256::from_i128(-1)));
    EXPECT_FALSE(fits("address", U256::from_hex("0x1" + std::string(40, '0'))));
    EXPECT_TRUE(fits("bool", U256::of(true)));
    EXPECT_FALSE(fits("bool", U256::of(2)));
    EXPECT_FALSE(fits("bytes31", U256::of(1)));
    EXPECT_TRUE(fits("bytes32", U256::of(1)));

    EXPECT_THROW(encode_call("approve(address,uint256)", {U256{}}), std::invalid_argument);
    EXPECT_THROW(encode_call("decimals()", {U256{}}), std::invalid_argument);
}

TEST(Abi, RejectsBadSignatures) {
    for (const char* s : {"",
                          "f",
                          "(uint256)",
                          "1f(uint256)",
                          "f g(uint256)",
                          "f(uint256",
                          "f(uint256(",
                          "f(uint256))",
                          "f(uint256)x",
                          "f(uint256,)",
                          "f(,uint256)",
                          "f(())",
                          "f(uint)",
                          "f(uint7)",
                          "f(uint12)", // 除以 8 取整是 1，只有「位数是 8 的倍数」这一条能挡住
                          "f(int250)",
                          "f(uint264)",
                          "f(uint0)",
                          "f(uint08)",
                          "f(bytes0)",
                          "f(bytes33)",
                          "f(bytes)",
                          "f(string)",
                          "f(uint256[])",
                          "f(uint256[2])",
                          "f((uint256)[])",
                          "f(uint256 a)",
                          "f(uint256, uint256)",
                          "f(Address)"})
        EXPECT_THROW(selector(s), std::invalid_argument) << s;
}

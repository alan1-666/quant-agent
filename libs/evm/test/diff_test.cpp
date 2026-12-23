// 和 eth-account 随机对照：同样的输入，两套互不相干的实现要得到同样的字节。
// 夹具的格式和生成方法见 gen_eth_account.py。

#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "quant/evm/abi.hpp"
#include "quant/evm/eip712.hpp"
#include "quant/evm/keccak.hpp"
#include "quant/evm/sign.hpp"
#include "quant/evm/tx.hpp"

using namespace quant::evm;

namespace {

PrivateKey key(const std::string& i) {
    return PrivateKey(keccak256("quant-evm-test-key-" + i).be);
}

U256 text_hash(const std::string& hex) {
    return keccak256(from_hex(hex));
}

void check_signature(const PrivateKey& k, const U256& hash, const std::string& r,
                     const std::string& s, const std::string& v) {
    Signature want = Signature::from_vrs(std::stoul(v), U256::from_hex(r), U256::from_hex(s));
    EXPECT_EQ(k.sign(hash), want);
    EXPECT_EQ(recover(hash, want), k.address());
}

void check_tx(const std::vector<std::string>& f) {
    Eip1559Tx tx;
    tx.chain_id = U256::from_dec(f[1]).to_u64();
    tx.nonce = U256::from_dec(f[2]).to_u64();
    tx.max_priority_fee = U256::from_dec(f[3]);
    tx.max_fee = U256::from_dec(f[4]);
    tx.gas_limit = U256::from_dec(f[5]).to_u64();
    tx.to = Address::parse(f[6]);
    tx.value = U256::from_dec(f[7]);
    tx.data = from_hex(f[8]);
    PrivateKey k = key(f[0]);
    SignedTx out = sign(tx, k);
    // 交易哈希是整笔原始交易的 keccak256，哈希相等就是逐字节相等，夹具里不用再存一份原始交易。
    EXPECT_EQ(out.hash, U256::from_hex(f[9]));
    EXPECT_EQ(out.hash, keccak256(out.raw));
    EXPECT_EQ(k.address().str(), f[10]);
    EXPECT_EQ(recover(signing_hash(tx), k.sign(signing_hash(tx))), k.address());
}

void check_agent(const std::vector<std::string>& f) {
    U256 domain = domain_separator({"Exchange", "1", 1337, {}});
    U256 agent = hash_struct("Agent(string source,bytes32 connectionId)",
                             {keccak256(f[1]), U256::from_hex(f[2])});
    check_signature(key(f[0]), typed_data_hash(domain, agent), f[3], f[4], f[5]);
}

void check_mail(const std::vector<std::string>& f) {
    auto text = [](const std::string& hex) {
        Bytes b = from_hex(hex);
        return std::string(b.begin(), b.end());
    };
    auto person = [](const std::string& name, const std::string& wallet) {
        return hash_struct("Person(string name,address wallet)",
                           {text_hash(name), Address::parse(wallet).word()});
    };
    U256 domain = domain_separator(
        {text(f[1]), text(f[2]), U256::from_dec(f[3]).to_u64(), Address::parse(f[4])});
    U256 mail =
        hash_struct("Mail(Person from,Person to,string contents)Person(string name,address wallet)",
                    {person(f[5], f[6]), person(f[7], f[8]), text_hash(f[9])});
    check_signature(key(f[0]), typed_data_hash(domain, mail), f[10], f[11], f[12]);
}

void check_abi(const std::vector<std::string>& f) {
    std::vector<U256> words;
    std::istringstream values(f[2]);
    for (std::string v; std::getline(values, v, ',');) {
        if (v.size() == 42 && v.starts_with("0x"))
            words.push_back(Address::parse(v).word());
        else if (v.starts_with("0x"))
            words.push_back(U256::from_hex(v));
        else if (v.starts_with("-"))
            words.push_back(U256::from_i128(-U256::from_dec(v.substr(1)).to_i128()));
        else
            words.push_back(U256::from_dec(v));
    }
    Bytes want = from_hex(f[3]);
    bool call = f[0] != "-";
    if (call) {
        EXPECT_EQ(encode_call(f[0] + f[1], words), want);
    }
    EXPECT_EQ(decode_words(f[1], ByteView(want).subspan(call ? 4 : 0)), words);
}

} // namespace

TEST(EthAccount, MatchesByteForByte) {
    std::ifstream in(QUANT_EVM_FIXTURE);
    ASSERT_TRUE(in);
    std::map<std::string, int> seen;
    int n = 0;
    for (std::string line; std::getline(in, line);) {
        SCOPED_TRACE("夹具第 " + std::to_string(++n) + " 行");
        std::istringstream s(line);
        std::string kind;
        s >> kind;
        std::vector<std::string> f;
        for (std::string item; s >> item;)
            f.push_back(item);
        ++seen[kind];
        if (kind == "tx" && f.size() == 11)
            check_tx(f);
        else if (kind == "agent" && f.size() == 6)
            check_agent(f);
        else if (kind == "mail" && f.size() == 13)
            check_mail(f);
        else if (kind == "abi" && f.size() == 4)
            check_abi(f);
        else
            FAIL() << "看不懂的行";
        if (HasFailure())
            break; // 一处错通常处处错，不刷屏
    }
    EXPECT_EQ(seen,
              (std::map<std::string, int>{{"tx", 240}, {"agent", 20}, {"mail", 20}, {"abi", 36}}));
}

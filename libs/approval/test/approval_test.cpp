#include "quant/approval/approval.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

using namespace quant::approval;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kIssued = 1'800'000'000'000'000'000;
constexpr std::int64_t kNow = kIssued + 60'000'000'000;
constexpr std::int64_t kExpires = kIssued + 90 * std::int64_t{86'400'000'000'000};
constexpr std::int64_t kOne = 100'000'000;
// printf '\0asm fake strategy' | shasum -a 256
const std::string kWasm("\0asm fake strategy", 18);
const std::string kSha = "e76f4b219c3954a03390e17e729c01891ba67e2c57aabf68b9a2c019a8cd4435";

std::string to_hex(const unsigned char* p, std::size_t n) {
    std::string out;
    char buf[3];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof buf, "%02x", p[i]);
        out += buf;
    }
    return out;
}

// 现场生成的钥匙，不进仓库。
struct Key {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{
        EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), &EVP_PKEY_free};
    std::string public_hex() const {
        unsigned char raw[32];
        std::size_t n = sizeof raw;
        EXPECT_EQ(EVP_PKEY_get_raw_public_key(key.get(), raw, &n), 1);
        return to_hex(raw, n);
    }
    std::string id() const {
        unsigned char raw[32], hash[32];
        std::size_t n = sizeof raw;
        EXPECT_EQ(EVP_PKEY_get_raw_public_key(key.get(), raw, &n), 1);
        EXPECT_EQ(EVP_Digest(raw, n, hash, nullptr, EVP_sha256(), nullptr), 1);
        return to_hex(hash, 8);
    }
    std::string sign(const std::string& text) const {
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                                    &EVP_MD_CTX_free);
        unsigned char sig[64];
        std::size_t n = sizeof sig;
        EXPECT_EQ(EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()), 1);
        EXPECT_EQ(EVP_DigestSign(ctx.get(), sig, &n,
                                 reinterpret_cast<const unsigned char*>(text.data()), text.size()),
                  1);
        return to_hex(sig, n);
    }
};

class Approval : public ::testing::Test {
protected:
    void SetUp() override {
        auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root = fs::temp_directory_path() /
               ("quant_approval_" + std::to_string(::getpid()) + "_" + info->name());
        fs::remove_all(root);
        fs::create_directories(root / "demotions");
        fs::create_directories(dir());
        put("strategy.wasm", kWasm);
        policy.public_keys = {Key().public_hex(), key.public_hex()}; // 可以同时认几把
        policy.accounts = {{7, Mode::Live}, {8, Mode::Live}, {101, Mode::Paper}};
    }
    void TearDown() override { fs::remove_all(root); }

    fs::path dir() const { return root / "strategies.d" / "3"; }
    void put(const char* name, const std::string& data) const {
        std::ofstream(dir() / name, std::ios::binary | std::ios::trunc) << data;
    }

    static json paper() {
        return {{"candidate_id", 12},       {"strategy_id", 3},      {"sha256", kSha},
                {"stage", "PAPER"},         {"account_id", 101},     {"mode", "paper"},
                {"capital", 10'000 * kOne}, {"leverage_bp", 10'000}, {"instruments", {1, 2}}};
    }
    static json live() {
        json m = paper();
        m.update({{"stage", "LIVE_SMALL"},
                  {"account_id", 7},
                  {"mode", "live"},
                  {"capital", 500 * kOne}});
        return m;
    }
    static json payload() {
        return {{"purpose", "quant-strategy-approval"},
                {"version", 1},
                {"sha256", kSha},
                {"stage", "LIVE_SMALL"},
                {"strategy_id", 3},
                {"account_id", 7},
                {"max_capital", 500 * kOne},
                {"max_leverage_bp", 10'000},
                {"issued_at_ns", kIssued},
                {"expires_at_ns", kExpires}};
    }
    void put_approval(const json& p, const Key& k) const {
        std::string text = p.dump();
        put("approval.json",
            json{{"payload", text}, {"signature", k.sign(text)}, {"key_id", k.id()}}.dump());
    }
    // 一个能通过的实盘策略，测试在它上面改一处。
    void good_live() const {
        put("manifest.json", live().dump());
        put_approval(payload(), key);
    }

    Strategy get(std::int64_t now = kNow, std::string_view name = "3") const {
        return load(root, name, policy, now);
    }
    // 被拒绝，而且说的是这个原因。
    void refused(const std::string& why, std::int64_t now = kNow, std::string_view name = "3") {
        try {
            get(now, name);
            ADD_FAILURE() << "应该拒绝：" << why;
        } catch (const Rejected& e) {
            EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
        }
    }

    fs::path root;
    Key key;
    Policy policy;
};

} // namespace

TEST_F(Approval, PaperNeedsNoSignature) {
    put("manifest.json", paper().dump());
    Strategy s = get();
    EXPECT_EQ(s.candidate_id, 12u);
    EXPECT_EQ(s.strategy_id, 3u);
    EXPECT_EQ(s.account_id, 101u);
    EXPECT_EQ(s.stage, Stage::Paper);
    EXPECT_EQ(s.capital, 10'000 * kOne);
    EXPECT_EQ(s.leverage_bp, 10'000);
    EXPECT_EQ(s.instruments, (std::vector<std::uint32_t>{1, 2}));
    EXPECT_EQ(s.issued_at_ns, 0); // trader 靠它认有没有签名
    EXPECT_EQ(s.expires_at_ns, 0);
    EXPECT_EQ(std::string(s.wasm.begin(), s.wasm.end()), kWasm);
}

TEST_F(Approval, SignedLiveLoads) {
    good_live();
    Strategy s = get();
    EXPECT_EQ(s.stage, Stage::LiveSmall);
    EXPECT_EQ(s.account_id, 7u);
    EXPECT_EQ(s.capital, 500 * kOne);
    EXPECT_EQ(s.issued_at_ns, kIssued);
    EXPECT_EQ(s.expires_at_ns, kExpires);

    json m = live(); // 比批准的少用一点，可以
    m["capital"] = 100 * kOne;
    put("manifest.json", m.dump());
    EXPECT_EQ(get().capital, 100 * kOne);
}

// 完成标准里点名的三种情况。
TEST_F(Approval, LiveWithoutSignatureIsRefused) {
    put("manifest.json", live().dump());
    refused("没有签名");
}

TEST_F(Approval, SignatureForAnotherModuleIsRefused) {
    good_live();
    json p = payload();
    p["sha256"] = std::string(64, 'a');
    put_approval(p, key);
    refused("批准的是另一个模块");

    good_live(); // 反过来：换掉 .wasm，清单跟着改，签名还是原来的
    put("strategy.wasm", kWasm + "x");
    refused("sha256 和清单对不上");
}

TEST_F(Approval, SignatureFromBeforeTheLastDemotionIsRefused) {
    good_live();
    record_demotion(root, 3, kIssued - 1); // 降级在前、签名在后：可以
    EXPECT_NO_THROW(get());
    record_demotion(root, 3, kIssued); // 同一时刻也不行，要严格晚于
    refused("早于最近一次降级");
    record_demotion(root, 3, kIssued - 5); // 补记一条更早的，不会把最近一次盖掉
    refused("早于最近一次降级");

    json p = payload(); // 重新批准
    p["issued_at_ns"] = kIssued + 1;
    put_approval(p, key);
    EXPECT_NO_THROW(get());
}

TEST_F(Approval, DemotionOfOneStrategyDoesNotTouchAnother) {
    good_live();
    record_demotion(root, 33, kNow);
    EXPECT_NO_THROW(get());
    EXPECT_EQ(last_demotion(root, 3), 0);
    EXPECT_EQ(last_demotion(root, 33), kNow);
}

TEST_F(Approval, UnreadableDemotionsFailClosed) {
    good_live();
    std::ofstream(root / "demotions" / "3.x") << "";
    refused("看不懂的文件");
    fs::remove_all(root / "demotions");
    refused("降级记录目录");
    EXPECT_THROW(record_demotion(root, 3, kNow), std::system_error);
}

TEST_F(Approval, ManifestCannotGoBeyondTheApproval) {
    good_live();
    auto with = [&](const char* field, json value) {
        json m = live();
        m[field] = std::move(value);
        put("manifest.json", m.dump());
    };
    with("capital", 500 * kOne + 1);
    refused("资金超过");
    with("leverage_bp", 10'001);
    refused("杠杆超过");
    with("account_id", 8); // 换成另一个实盘账户
    refused("不是这个账户");
    with("stage", "LIVE");
    refused("批准的阶段是 LIVE_SMALL");
    with("sha256", std::string(64, 'b'));
    refused("sha256 和清单对不上");
}

TEST_F(Approval, SignatureIsBoundToTheStrategy) {
    good_live();
    fs::rename(dir(), root / "strategies.d" / "4");
    refused("和目录名不一致", kNow, "4");
    json m = live();
    m["strategy_id"] = 4;
    std::ofstream(root / "strategies.d/4/manifest.json", std::ios::trunc) << m.dump();
    refused("不是这个策略号", kNow, "4");
}

TEST_F(Approval, AccountModeComesFromThisMachine) {
    json m = paper();
    m["account_id"] = 7; // 清单说是模拟，本机配置里 7 是实盘
    put("manifest.json", m.dump());
    refused("本机配置里不是 paper");
    m["account_id"] = 9;
    put("manifest.json", m.dump());
    refused("没有账户 9");
    m = paper();
    m["mode"] = "live"; // 阶段是模拟盘，却要用实盘模式
    m["account_id"] = 7;
    put("manifest.json", m.dump());
    refused("不能用 live 模式");
    m = live();
    m["mode"] = "paper";
    put("manifest.json", m.dump());
    refused("不能用 paper 模式");
}

TEST_F(Approval, UnknownOrForgedKeyIsRefused) {
    good_live();
    Key other;
    put_approval(payload(), other);
    refused("不认识签名用的公钥");
    std::string text = payload().dump(); // 用别的钥匙签，却写我们的编号
    put("approval.json",
        json{{"payload", text}, {"signature", other.sign(text)}, {"key_id", key.id()}}.dump());
    refused("签名验不过");
    policy.public_keys.clear();
    refused("不认识签名用的公钥");
    policy.public_keys = {"abc"};
    refused("配置里的公钥");
}

TEST_F(Approval, SignedBytesCannotBeChanged) {
    good_live();
    std::string text = payload().dump(), sig = key.sign(text);
    json changed = payload();
    changed["max_capital"] = 5000 * kOne;
    put("approval.json",
        json{{"payload", changed.dump()}, {"signature", sig}, {"key_id", key.id()}}.dump());
    refused("签名验不过");
    // 意思一样、只多一个空格也不行：验的是原来的字节
    put("approval.json",
        json{{"payload", text + " "}, {"signature", sig}, {"key_id", key.id()}}.dump());
    refused("签名验不过");
    put("approval.json",
        json{{"payload", text}, {"signature", sig.substr(2)}, {"key_id", key.id()}}.dump());
    refused("64 字节");
}

TEST_F(Approval, SignatureForAnotherPurposeIsRefused) {
    good_live();
    json p = payload();
    p["purpose"] = "别的用途";
    put_approval(p, key);
    refused("不是策略批准");
    p = payload();
    p["version"] = 2;
    put_approval(p, key);
    refused("版本不认识");
}

TEST_F(Approval, TimeLimits) {
    good_live();
    EXPECT_NO_THROW(get(kExpires - 1));
    refused("过期", kExpires);
    EXPECT_NO_THROW(get(kIssued));
    refused("在将来", kIssued - 1);
}

TEST_F(Approval, TruncatedFilesAreRefused) {
    good_live();
    std::string manifest = live().dump();
    std::string text = payload().dump();
    std::string approval =
        json{{"payload", text}, {"signature", key.sign(text)}, {"key_id", key.id()}}.dump();
    // 在每一个字节处截断，都不能通过，也不能抛别的异常
    for (std::size_t n = 0; n < manifest.size(); ++n) {
        put("manifest.json", manifest.substr(0, n));
        EXPECT_THROW(get(), Rejected) << n;
    }
    put("manifest.json", manifest);
    for (std::size_t n = 0; n < approval.size(); ++n) {
        put("approval.json", approval.substr(0, n));
        EXPECT_THROW(get(), Rejected) << n;
    }
    put("approval.json", approval);
    put("strategy.wasm", kWasm.substr(0, 10));
    refused("sha256 和清单对不上");
    put("strategy.wasm", kWasm);
    EXPECT_NO_THROW(get());
}

TEST_F(Approval, MissingFilesAreRefused) {
    refused("缺 manifest.json");
    good_live();
    fs::remove(dir() / "strategy.wasm");
    refused("缺 strategy.wasm");
    refused("打不开", kNow, "5");
}

TEST_F(Approval, HugeFilesAreRefusedWithoutReadingThem) {
    good_live();
    for (const char* name : {"manifest.json", "approval.json", "strategy.wasm"}) {
        good_live();
        put("strategy.wasm", kWasm);
        fs::resize_file(dir() / name, std::uintmax_t{1} << 40); // 稀疏文件，不占盘
        refused("超过");
        fs::remove(dir() / name);
    }
    good_live();
    put("strategy.wasm", std::string((1 << 20) + 1, 'x')); // 模块最多 1 MB
    refused("超过");
    put("strategy.wasm", std::string(1 << 20, 'x'));
    refused("sha256");
}

TEST_F(Approval, PathsCannotLeaveTheDirectory) {
    good_live();
    for (const char* name : {"", ".", "..", "../3", "3/../3", "3/", "/3", "03", "+3", "-3", "3 ",
                             "3\n", "99999999999999999999", "2147483648", "0"})
        refused("必须是策略号", kNow, name);

    // 整个目录是符号链接
    fs::create_directory_symlink(dir(), root / "strategies.d" / "6");
    refused("符号链接", kNow, "6");
    // 单个文件是符号链接，哪怕指向的内容是对的
    for (const char* name : {"manifest.json", "approval.json", "strategy.wasm"}) {
        fs::rename(dir() / name, root / name);
        fs::create_symlink(root / name, dir() / name);
        refused("是符号链接");
        fs::remove(dir() / name);
        fs::rename(root / name, dir() / name);
    }
    EXPECT_NO_THROW(get());
    // 管道不会让它卡住
    fs::remove(dir() / "manifest.json");
    ASSERT_EQ(::mkfifo((dir() / "manifest.json").c_str(), 0600), 0);
    refused("不是普通文件");
}

TEST_F(Approval, OddNumbersAndTypesAreRefused) {
    for (const char* field :
         {"candidate_id", "strategy_id", "account_id", "capital", "leverage_bp"})
        for (const char* value : {"-1", "0", "1.0", "1e3", "\"7\"", "null", "true",
                                  "9223372036854775808", "99999999999999999999999"}) {
            json m = paper();
            m[field] = "@";
            std::string text = m.dump();
            put("manifest.json", text.replace(text.find("\"@\""), 3, value));
            refused(field);
        }
    for (const char* value : {"[]", "{}", "[1,\"2\"]", "[0]", "[1.5]", "[-1]", "[4294967296]"}) {
        json m = paper();
        m["instruments"] = json::parse(value);
        put("manifest.json", m.dump());
        refused("instruments");
    }
    json m = paper();
    m["stage"] = "RETIRED";
    put("manifest.json", m.dump());
    refused("不认识的阶段");
}

TEST_F(Approval, ListSkipsUnfinishedWrites) {
    fs::create_directories(root / "strategies.d" / ".tmp-9");
    fs::create_directories(root / "strategies.d" / "12");
    EXPECT_EQ(list(root), (std::vector<std::string>{"12", "3"}));
}

// 夹具由 Python 那边写出来（tests/approval/test_interop.py 说明怎么来的）：
// 清单、签名都是 pull.py 和 keys.py 的真实输出。钥匙仅测试用，私钥签完就丢了。
TEST(ApprovalInterop, LoadsWhatPythonWrote) {
    fs::path root = fs::path(QUANT_APPROVAL_FIXTURES) / "python";
    std::ifstream in(root / "public_key.txt");
    std::string key;
    in >> key;
    Policy policy{{key}, {{7, Mode::Live}, {101, Mode::Paper}}};

    ASSERT_EQ(list(root), (std::vector<std::string>{"1", "2"}));
    Strategy paper = load(root, "1", policy, kNow);
    EXPECT_EQ(paper.stage, Stage::Paper);
    EXPECT_EQ(paper.capital, 10'000 * kOne);
    Strategy live = load(root, "2", policy, kNow);
    EXPECT_EQ(live.stage, Stage::LiveSmall);
    EXPECT_EQ(live.account_id, 7u);
    EXPECT_EQ(live.capital, 50'012'345'678);
    EXPECT_EQ(live.instruments, (std::vector<std::uint32_t>{1, 2}));
    EXPECT_EQ(live.expires_at_ns, kExpires);
    EXPECT_THROW(load(root, "2", policy, kExpires), Rejected);
    EXPECT_EQ(last_demotion(root, 2), kIssued - 1);
}

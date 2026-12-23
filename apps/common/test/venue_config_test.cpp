#include "venue_config.hpp"

#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

namespace quant::app {
namespace {

using nlohmann::json;
namespace fs = std::filesystem;

class VenueConfig : public ::testing::Test {
protected:
    void SetUp() override {
        root = fs::temp_directory_path() /
               ("quant_cfg_" + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::create_directories(root);
    }
    void TearDown() override { fs::remove_all(root); }
    std::string file(const std::string& name, const std::string& text, mode_t mode = 0600) {
        const std::string path = (root / name).string();
        std::ofstream(path) << text;
        EXPECT_EQ(::chmod(path.c_str(), mode), 0);
        return path;
    }
    // 报错里要说清是哪里，但不能带凭证。
    static void refuses(const std::function<void()>& f, const std::string& mention) {
        try {
            f();
            ADD_FAILURE() << "应该拒绝：" << mention;
        } catch (const std::invalid_argument& e) {
            const std::string what = e.what();
            EXPECT_NE(what.find(mention), std::string::npos) << what;
            EXPECT_EQ(what.find("topsecret"), std::string::npos) << what;
        }
    }
    static std::string key(char c) { return "0x" + std::string(64, c); } // 只在测试里用，没有钱
    fs::path root;
};

TEST_F(VenueConfig, SecretFileMustBePrivate) {
    const std::string body = R"({"api_key":"topsecret","secret":"topsecret"})";
    EXPECT_EQ(read_secret(file("ok", body))["api_key"], "topsecret");
    EXPECT_EQ(read_secret(file("readonly", body, 0400))["api_key"], "topsecret");
    refuses([&] { read_secret(file("group", body, 0640)); }, "chmod 600");
    refuses([&] { read_secret(file("other", body, 0604)); }, "chmod 600");
    refuses([&] { read_secret((root / "missing").string()); }, "打不开");
    refuses([&] { read_secret(root.string()); }, "不是普通文件");
    refuses([&] { read_secret(file("broken", R"({"api_key":"topsecret",)")); }, "JSON");
    refuses([&] { read_secret(file("list", R"(["topsecret"])")); }, "JSON");
    fs::create_symlink(root / "ok", root / "link");
    refuses([&] { read_secret((root / "link").string()); }, "打不开");
}

TEST_F(VenueConfig, Binance) {
    const std::string secret = file("k", R"({"api_key":"a","secret":"topsecret"})");
    const json account = {{"credentials_file", secret}, {"leverage", 3}, {"isolated", true}};
    const auto c =
        binance_config({{"network", "testnet"}, {"channel", "ws_api"}, {"countdown_seconds", 60}},
                       {}, {{.account_id = 7, .options = account}});
    EXPECT_EQ(c.rest.host, "demo-fapi.binance.com");
    EXPECT_EQ(c.stream.host, "demo-fstream.binance.com");
    EXPECT_EQ(c.ws_api.host, "testnet.binancefuture.com");
    EXPECT_EQ(c.channel, venues::binance::Channel::WsApi);
    EXPECT_EQ(c.countdown.count(), 60'000);
    ASSERT_EQ(c.accounts.size(), 1U);
    EXPECT_EQ(c.accounts[0].account_id, 7U);
    EXPECT_EQ(c.accounts[0].leverage, 3);
    EXPECT_TRUE(c.accounts[0].isolated);
    EXPECT_EQ(c.accounts[0].credentials.secret, "topsecret");

    EXPECT_EQ(binance_config({{"network", "mainnet"}}, {}, {}).rest.host, "fapi.binance.com");
    refuses([] { binance_config(json::object(), {}, {}); }, "network"); // 接哪个网必须写明
    refuses([] { binance_config({{"network", "main"}}, {}, {}); }, "network");
    refuses([] { binance_config({{"network", "mainnet"}, {"chanel", "rest"}}, {}, {}); }, "chanel");
    auto with = [&](auto change) {
        json a = account;
        change(a);
        binance_config({{"network", "mainnet"}}, {}, {{.account_id = 7, .options = a}});
    };
    refuses([&] { with([](json& a) { a.erase("leverage"); }); }, "leverage");
    refuses([&] { with([](json& a) { a["secret"] = "topsecret"; }); }, "不认识这个字段");
    refuses(
        [&] {
            with([&](json& a) {
                a["credentials_file"] = file("half", R"({"api_key":"topsecret"})");
            });
        },
        "secret");
}

TEST_F(VenueConfig, Hyperliquid) {
    const std::string master = "0x" + std::string(40, 'b');
    const json account = {{"credentials_file", file("k", json{{"private_key", key('1')}}.dump())},
                          {"master", master},
                          {"leverage", 2}};
    auto c = hyperliquid_config({{"network", "testnet"}, {"weight_per_minute", 600}}, {},
                                {{.account_id = 9, .options = account}});
    EXPECT_FALSE(c.client.mainnet);
    EXPECT_EQ(c.client.api.host, "api.hyperliquid-testnet.xyz");
    EXPECT_EQ(c.weight_per_minute, 600);
    ASSERT_EQ(c.accounts.size(), 1U);
    EXPECT_EQ(c.accounts[0].leverage, 2);
    EXPECT_EQ(evm::to_hex(c.accounts[0].master.bytes), master);
    EXPECT_FALSE(c.accounts[0].sub_account);

    auto with = [&](auto change) {
        json a = account;
        change(a);
        hyperliquid_config({{"network", "mainnet"}}, {}, {{.account_id = 9, .options = a}});
    };
    refuses([&] { with([](json& a) { a["master"] = "0x12"; }); }, "master");
    refuses([&] { with([](json& a) { a.erase("master"); }); }, "master");
    refuses(
        [&] {
            with([&](json& a) {
                a["credentials_file"] = file("bad", R"({"private_key":"topsecret"})");
            });
        },
        "private_key");
}

TEST_F(VenueConfig, Uniswap) {
    EXPECT_EQ(uniswap_config(json::object(), {}, {}).nodes.size(), 1U); // 只看行情，用公共节点
    const json account = {{"credentials_file", file("k", json{{"private_key", key('2')}}.dump())}};
    const std::string nodes =
        file("n", R"({"nodes":["https://a.example/topsecret","https://b.example/x"]})");
    const auto c = uniswap_config(
        {{"nodes_file", nodes}, {"journal_dir", root.string()}, {"max_funds", "500"}}, {},
        {{.account_id = 5, .options = account}});
    EXPECT_EQ(c.nodes.size(), 2U);
    EXPECT_EQ(c.max_funds, 500 * core::kMoneyOne);
    ASSERT_EQ(c.accounts.size(), 1U);
    EXPECT_EQ(c.accounts[0].private_key, key('2'));
    refuses([&] { uniswap_config(json::object(), {}, {{.account_id = 5, .options = account}}); },
            "journal_dir"); // 有账户就一定要有流水，不然重启会忘掉在途的交易
    refuses(
        [&] {
            uniswap_config({{"nodes_file", file("e", R"({"nodes":["https://topsecret",7]})")}}, {},
                           {});
        },
        "nodes");
}

} // namespace
} // namespace quant::app

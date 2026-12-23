// 配置，和整个进程：命令行、退出码、systemd 通知，再对着一条假链跑完整的一遍。

#include <csignal>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <initializer_list>

#include <boost/asio/steady_timer.hpp>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../libs/venues/uniswap_v3/test/fake_chain.hpp"
#include "world.hpp"

extern char** environ;

using namespace quant;
using namespace quant::guard;
using namespace quant::guard::test;
namespace uni = quant::venues::uniswap_v3;

namespace {

const std::string kKey = evm::keccak256("quant-guard-process-test").hex();

class GuardProcess : public testing::Test {
protected:
    Dir dir;
    asio::io_context io;
    asio::ssl::context tls{asio::ssl::context::tls_client};
    uni::test::FakeChain chain;
    uni::test::FakeNode node{chain};
    net::test::Server server{io, nullptr, node.script()};
    asio::steady_timer miner{io};
    evm::Address me = evm::PrivateKey::from_hex(kKey).address();
    std::vector<pid_t> children;

    void SetUp() override {
        chain.genesis(core::utc_now_ns() / 1'000'000'000 - 1, uni::test::kSqrtPrice);
        auto& w = chain.wallet(me);
        w.eth = uni::test::Int(1) << 57;
        w.usdc = 1'000'000'000;
        w.weth = uni::test::Int(1'000'000'000'000'000'000);
        mine();
    }
    void TearDown() override {
        for (const pid_t pid : children) { // 只收自己起的
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
        }
    }
    void mine() {
        miner.expires_after(20ms);
        miner.async_wait([this](boost::system::error_code ec) {
            if (ec)
                return;
            chain.mine();
            mine();
        });
    }
    std::string file(const std::string& name, const std::string& text) const {
        const std::string path = dir / name;
        std::ofstream(path) << text;
        ::chmod(path.c_str(), 0600);
        return path;
    }
    // config/guard.example.json，凭证和目录换成现场生成的
    json example() const {
        json c = json::parse(std::ifstream(QUANT_REPO "/config/guard.example.json"));
        c["state_dir"] = dir / "state";
        c["refdata"] = file("refdata.json", R"({"instruments":[{"id":3,"venue":"uniswap_v3_arb",
            "kind":"spot","symbol":"WETHUSDC_500","price_exp":4,"qty_exp":4,"tick":"0.0001",
            "lot":"0.0001","min_notional":"1","maker_fee":"0","taker_fee":"0.0005","slippage":"0",
            "pool":{"base_decimals":18,"quote_decimals":6,"gas_units":300000,
                    "max_impact":"0.05"}}]})");
        json& a = c["accounts"];
        a[0]["gateway"]["credentials_file"] =
            file("bn.json", R"({"api_key":"a","secret":"topsecret"})");
        const std::string key = file("key.json", json{{"private_key", kKey}}.dump());
        a[1]["gateway"]["credentials_file"] = key;
        a[2]["gateway"]["credentials_file"] = key;
        a[2]["options"]["nodes_file"] = file(
            "nodes.json",
            json{{"nodes", {"http://127.0.0.1:" + std::to_string(server.endpoint().port) + "/x"}}}
                .dump());
        return c;
    }
    // 只留链上那个账户：另外两家的地址是写死的，测试不许连外网
    json local() const {
        json c = example();
        c["accounts"] = json::array({c["accounts"][2]});
        c["interval_seconds"] = 1;
        c["port"] = free_port();
        c["trader_port"] = 1;
        return c;
    }
    std::uint16_t free_port() const {
        asio::io_context other;
        asio::ip::tcp::acceptor a(other, {asio::ip::address_v4::loopback(), 0});
        return a.local_endpoint().port();
    }

    pid_t start(std::vector<std::string> args) {
        args.insert(args.begin(), RISK_GUARD_BIN);
        std::vector<char*> argv;
        for (std::string& a : args)
            argv.push_back(a.data());
        argv.push_back(nullptr);
        pid_t pid = 0;
        EXPECT_EQ(::posix_spawn(&pid, RISK_GUARD_BIN, nullptr, nullptr, argv.data(), environ), 0);
        children.push_back(pid);
        return pid;
    }
    // 等它退出，返回退出码。等的时候假链照常转。到时候还不退出就杀掉，不留下孤儿进程。
    int wait(pid_t pid) {
        int status = 0;
        if (!run_until(io, [&] { return ::waitpid(pid, &status, WNOHANG) == pid; })) {
            ADD_FAILURE() << "10 秒没有退出";
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
        std::erase(children, pid);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    int exit_code(const json& config, std::initializer_list<std::string> more = {}) {
        std::vector<std::string> args{"--config", file("once.json", config.dump())};
        args.insert(args.end(), more);
        return wait(start(args));
    }
};

TEST_F(GuardProcess, ExampleConfigLoads) {
    const Config c = load_config(file("guard.json", example().dump()));
    ASSERT_EQ(c.accounts.size(), 3u);
    EXPECT_EQ(c.interval, 5s);
    EXPECT_EQ(c.port, 8089);
    EXPECT_EQ(c.accounts[0].venue, core::Venue::BinanceUm);
    EXPECT_EQ(c.accounts[0].max_exposure, 3'000 * kMoneyOne);
    EXPECT_EQ(c.accounts[1].day_loss, 5'000'000); // 没写就是 5%
    const auto& h = std::get<venues::hyperliquid::Config>(c.accounts[1].gateway);
    EXPECT_EQ(h.weight_per_minute, 400);
    // 流水不和 trader 共用
    EXPECT_EQ(std::get<uni::Config>(c.accounts[2].gateway).journal_dir, dir / "state" + "/journal");
}

TEST_F(GuardProcess, BadConfigIsRefusedWithoutLeaking) {
    const auto refused = [&](const std::string& mention, const std::function<void(json&)>& change) {
        json c = example();
        change(c);
        try {
            (void)load_config(file("guard.json", c.dump()));
            ADD_FAILURE() << "应该拒绝：" << mention;
        } catch (const std::exception& e) {
            const std::string what = e.what();
            EXPECT_NE(what.find(mention), std::string::npos) << what;
            EXPECT_EQ(what.find("topsecret"), std::string::npos) << what;
            EXPECT_EQ(what.find(kKey.substr(4, 20)), std::string::npos) << what;
        }
    };
    const auto account = [](int i, const char* key, const json& value) {
        return [=](json& c) { c["accounts"][static_cast<std::size_t>(i)][key] = value; };
    };
    refused("intervall", [](json& c) { c["intervall"] = 5; });
    refused("interval_seconds", [](json& c) { c["interval_seconds"] = 0; });
    refused("interval_seconds", [](json& c) { c["interval_seconds"] = 61; });
    refused("state_dir", [](json& c) { c.erase("state_dir"); });
    refused("refdata", [](json& c) { c.erase("refdata"); });
    refused("accounts", [](json& c) { c["accounts"] = json::array(); });
    refused("account_id", account(1, "account_id", 101));
    refused("venue", account(0, "venue", "okx"));
    refused("symbols", account(0, "symbols", json::array()));
    refused("symbols", account(0, "symbols", {"BTCUSDT", "BTCUSDT"}));
    refused("max_exposure", [](json& c) { c["accounts"][0].erase("max_exposure"); });
    refused("max_exposure", account(0, "max_exposure", 3000)); // 钱要写成字符串，不经过浮点
    refused("day_loss", account(0, "day_loss", "1"));
    refused("day_loss", account(0, "day_loss", "0"));
    refused("price_band", account(0, "price_band", "0.06")); // 比上限还宽
    refused("price_band_max", account(0, "price_band_max", "1"));
    refused("leverage", [](json& c) { c["accounts"][0]["gateway"]["leverage"] = 3; });
    refused("WETHUSDC_3000", account(2, "symbols", {"WETHUSDC_3000"}));
}

// 几个 Hyperliquid 账户共用一份限频。额度不够，锁住的那个会拖慢正常的那个
TEST_F(GuardProcess, HyperliquidAccountsShareOneBudget) {
    const auto load = [&](int accounts, std::initializer_list<int> weights, int seconds) {
        json c = example();
        const json one = c["accounts"][1];
        c["accounts"] = json::array();
        c["interval_seconds"] = seconds;
        for (int i = 0; i < accounts; ++i) {
            json a = one;
            a["account_id"] = 201 + i;
            a["options"].erase("weight_per_minute");
            if (static_cast<std::size_t>(i) < weights.size())
                a["options"]["weight_per_minute"] = weights.begin()[i];
            c["accounts"].push_back(a);
        }
        try {
            (void)load_config(file("guard.json", c.dump()));
            return std::string();
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
    };
    EXPECT_NE(load(2, {500}, 5).find("要写成一样的"), std::string::npos); // 第二个没写，是 400
    EXPECT_NE(load(2, {500, 100}, 5).find("要写成一样的"), std::string::npos);
    EXPECT_NE(load(2, {}, 5).find("至少要 496"), std::string::npos);
    EXPECT_EQ(load(2, {496, 496}, 5), "");
    EXPECT_EQ(load(1, {}, 1), "");
    EXPECT_NE(load(1, {319}, 1).find("至少要 320"), std::string::npos); // 查得勤，平时就要这么多
}

TEST_F(GuardProcess, ExitCodes) {
    EXPECT_EQ(exit_code(example(), {"--check"}), 0);
    EXPECT_EQ(node.requests, 0); // --check 不联网
    EXPECT_FALSE(std::filesystem::exists(dir / "state"));
    EXPECT_EQ(wait(start({})), 2);
    EXPECT_EQ(wait(start({"--config", dir / "nothing"})), 2);
    EXPECT_EQ(exit_code(example(), {"--chekc"}), 2);
    // --check 说没问题的，启动就不能因为配置再被拒绝：systemd 看到 2 就不拉起来了。
    // 这几样要到建客户端时才验得出来
    const auto refused = [&](const std::string& mention, const std::function<void(json&)>& change) {
        json c = example();
        change(c);
        const Log log(dir);
        EXPECT_EQ(exit_code(c, {"--check"}), 2) << mention;
        EXPECT_TRUE(log.has(mention)) << log.text();
        EXPECT_FALSE(log.has("topsecret")) << log.text();
    };
    refused("账户 101：币安的凭证必须是", [&](json& c) {
        c["accounts"][0]["gateway"]["credentials_file"] =
            file("bad.json", R"({"api_key":"abc-1","secret":"topsecret"})");
    });
    refused("账户 201：每分钟的权重", [](json& c) {
        c["interval_seconds"] = 60;
        c["accounts"][1]["options"]["weight_per_minute"] = 249; // 够用，但是限频器要 250
    });
    refused("账户 301：节点地址的格式不对", [&](json& c) {
        c["accounts"][2]["options"]["nodes_file"] = file("bad.json", R"({"nodes":["topsecret"]})");
    });
    refused("账户 301：", [&](json& c) {
        c["accounts"][2]["gateway"]["credentials_file"] =
            file("bad.json", R"({"private_key":"topsecret"})");
    });
    std::filesystem::create_directories(dir / "old");
    refused("账户 301：流水文件第 0 字节处的记录坏了", [&](json& c) {
        file("old/uniswap_v3-42161-" + evm::to_hex(me.bytes) + ".jsonl", "topsecret\n");
        c["accounts"][2]["options"]["journal_dir"] = dir / "old";
    });
    EXPECT_FALSE(std::filesystem::exists(dir / "state"));
    // 存盘坏了：不能当成没有锁
    std::filesystem::create_directories(dir / "state");
    file("state/state.json", R"({"version":1,"accou)");
    EXPECT_EQ(exit_code(example(), {"--check"}), 2);
    EXPECT_EQ(exit_code(local()), 2);
    EXPECT_EQ(exit_code(local(), {"--dry-run"}), 2);
    EXPECT_EQ(node.requests, 0);
}

// 起来、触发、清空、退出、重启后还锁着、人工解锁，全部用真的可执行文件
TEST_F(GuardProcess, WholeLifeAgainstAFakeChain) {
    json config = local();
    config["accounts"][0]["max_exposure"] = "100"; // 手里的 1 WETH 早超过了
    const auto port = config["port"].get<std::uint16_t>();
    const std::string path = file("guard.json", config.dump());
    const auto weth = [&] { return chain.wallet(me).weth; };

    const std::string sock = dir / "notify"; // systemd 的通知口
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    ASSERT_LT(sock.size(), sizeof at.sun_path); // 它有长度限制
    sock.copy(at.sun_path, sock.size());
    ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof at), 0);
    ::setenv("NOTIFY_SOCKET", sock.c_str(), 1);
    std::vector<std::string> notes;
    const auto noted = [&](std::size_t n) {
        return run_until(io, [&] {
            char buf[64];
            const ssize_t got = ::recv(fd, buf, sizeof buf, MSG_DONTWAIT);
            if (got > 0)
                notes.emplace_back(buf, static_cast<std::size_t>(got));
            return notes.size() >= n;
        });
    };

    // 演练：真的查了，但什么都没动
    pid_t pid = start({"--config", path, "--dry-run"});
    const int before = node.requests;
    ASSERT_TRUE(run_until(io, [&] { return node.requests > before + 4; }));
    ::kill(pid, SIGTERM);
    EXPECT_EQ(wait(pid), 0);
    EXPECT_EQ(weth(), uni::test::Int(1'000'000'000'000'000'000));
    EXPECT_TRUE(notes.empty());

    pid = start({"--config", path});
    ASSERT_TRUE(noted(3));
    EXPECT_EQ(notes[0], "READY=1");
    EXPECT_EQ(notes[1], "WATCHDOG=1");
    EXPECT_EQ(notes[2], "WATCHDOG=1");
    ::unsetenv("NOTIFY_SOCKET");
    // 同一个账户不能有两个守护：流水文件被占着
    EXPECT_EQ(exit_code([&] {
                  json other = config;
                  other["port"] = free_port();
                  return other;
              }()),
              2);
    EXPECT_EQ(wait(start({"--config", path, "--check"})), 0); // 开着的时候也能检查
    ASSERT_TRUE(run_until(io, [&] { return weth() < uni::test::Int(100'000'000'000'000); }));
    const auto state = [&] {
        return json::parse(http(io, tls, port, {.target = "/state"}).body)["accounts"][0];
    };
    ASSERT_TRUE(poll_until(io, [&] { return state()["positions"].empty(); }));
    ::kill(pid, SIGTERM);
    EXPECT_EQ(wait(pid), 0);
    EXPECT_TRUE(load_marks(dir / "state/state.json").at(301).tripped);

    // 重启之后 trader 又买了一点，不到上限，但是锁着就要清掉
    chain.wallet(me).weth = uni::test::Int(10'000'000'000'000'000);
    pid = start({"--config", path});
    ASSERT_TRUE(run_until(io, [&] { return weth() < uni::test::Int(100'000'000'000'000); }));
    EXPECT_EQ(http(io, tls, port,
                   {.method = "POST",
                    .target = "/cmd",
                    .headers = {{"Content-Type", "application/json"}},
                    .body = R"({"cmd":"reset","scope":"account:301"})"})
                  .status,
              200);
    EXPECT_FALSE(state()["tripped"].get<bool>());
    ::kill(pid, SIGINT);
    EXPECT_EQ(wait(pid), 0);
    EXPECT_FALSE(load_marks(dir / "state/state.json").at(301).tripped);
    ::close(fd);
}

} // namespace

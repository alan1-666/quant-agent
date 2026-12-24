#include "venue_config.hpp"

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "json_object.hpp"

namespace quant::app {

using nlohmann::json;

namespace {

bool mainnet(JsonObject& o) {
    const std::string network = o.text("network");
    if (network != "mainnet" && network != "testnet")
        bad_config(o.at("network"), "只能是 mainnet 或 testnet");
    return network == "mainnet";
}

std::string where(const AccountOptions& a) {
    return "账户 " + std::to_string(a.account_id) + " 的 gateway";
}

// 私钥、地址写错时，解析函数的报错不带原文，这里补上是哪个账户。
template <class F> auto parse(const std::string& at, F&& f) {
    try {
        return f();
    } catch (const std::exception& e) {
        bad_config(at, e.what());
    }
}

} // namespace

json read_secret(const std::string& path) {
    auto fail = [&](const std::string& why) -> void { bad_config("凭证文件 " + path, why); };
    // 先打开再查权限：查的和读的一定是同一个文件。最后一段是符号链接就不打开。
    // O_NONBLOCK 是怕路径指到一个管道，打开时就卡住。
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        fail("打不开：" + std::system_category().message(errno));
    std::string text;
    struct Close {
        int fd;
        ~Close() { ::close(fd); }
    } closer{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        fail("不是普通文件");
    if (st.st_uid != ::geteuid())
        fail("不属于运行这个程序的用户");
    if ((st.st_mode & 077) != 0)
        fail("别的用户也能访问，先 chmod 600");
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            fail("读不出来：" + std::system_category().message(errno));
        if (n == 0)
            break;
        text.append(buf, static_cast<std::size_t>(n));
        if (text.size() > 65'536)
            fail("太大了，不像凭证");
    }
    json j = json::parse(text, nullptr, false); // 不用抛异常的版本：它的报错里带原文
    if (!j.is_object())
        fail("不是合法的 JSON 对象");
    return j;
}

venues::binance::Config binance_config(const json& options, venues::MarketConfig market,
                                       const std::vector<AccountOptions>& accounts) {
    venues::binance::Config c;
    c.market = std::move(market);
    JsonObject o(options, "币安的 options");
    if (!mainnet(o)) {
        c.rest.host = "demo-fapi.binance.com";
        c.stream.host = "demo-fstream.binance.com";
        c.ws_api.host = "testnet.binancefuture.com";
    }
    if (const json* v = o.find("channel")) {
        if (*v == "ws_api")
            c.channel = venues::binance::Channel::WsApi;
        else if (*v != "rest")
            bad_config(o.at("channel"), "只能是 rest 或 ws_api");
    }
    std::int64_t seconds = c.countdown.count() / 1000;
    o.integer("countdown_seconds", seconds, 10, 3600);
    c.countdown = std::chrono::seconds(seconds);
    o.done();
    for (const AccountOptions& a : accounts) {
        JsonObject x(a.options, where(a));
        venues::binance::AccountConfig k{.account_id = a.account_id};
        k.leverage = static_cast<int>(x.integer("leverage", 1, 125));
        x.boolean("isolated", k.isolated);
        const json secret = read_secret(x.text("credentials_file"));
        x.done();
        JsonObject s(secret, where(a) + " 的凭证文件");
        k.credentials = {.api_key = s.text("api_key"), .secret = s.text("secret")};
        s.done();
        c.accounts.push_back(std::move(k));
    }
    return c;
}

venues::hyperliquid::Config hyperliquid_config(const json& options, venues::MarketConfig market,
                                               const std::vector<AccountOptions>& accounts) {
    venues::hyperliquid::Config c;
    c.market = std::move(market);
    JsonObject o(options, "Hyperliquid 的 options");
    if (!mainnet(o)) {
        c.client.mainnet = false;
        c.client.api.host = "api.hyperliquid-testnet.xyz";
    }
    std::int64_t weight = c.weight_per_minute;
    using venues::hyperliquid::Throttle;
    o.integer("weight_per_minute", weight, Throttle::kMinWeight, Throttle::kMaxWeight);
    c.weight_per_minute = static_cast<int>(weight);
    o.boolean("allow_without_dead_man", c.allow_without_dead_man);
    o.done();
    for (const AccountOptions& a : accounts) {
        JsonObject x(a.options, where(a));
        const std::int64_t leverage = x.integer("leverage", 1, 50);
        const std::string master = x.text("master");
        std::optional<evm::Address> sub;
        if (x.find("sub_account"))
            sub = parse(x.at("sub_account"),
                        [&] { return evm::Address::parse(x.text("sub_account")); });
        const json secret = read_secret(x.text("credentials_file"));
        x.done();
        JsonObject s(secret, where(a) + " 的凭证文件");
        c.accounts.push_back(
            {.account_id = a.account_id,
             .api_key = parse(s.at("private_key"),
                              [&] { return evm::PrivateKey::from_hex(s.text("private_key")); }),
             .master = parse(x.at("master"), [&] { return evm::Address::parse(master); }),
             .sub_account = sub,
             .leverage = leverage});
        s.done();
    }
    return c;
}

venues::uniswap_v3::Config uniswap_config(const json& options, venues::MarketConfig market,
                                          const std::vector<AccountOptions>& accounts) {
    venues::uniswap_v3::Config c;
    c.market = std::move(market);
    JsonObject o(options, "Uniswap 的 options");
    if (o.find("nodes_file")) {
        const json file = read_secret(o.text("nodes_file"));
        JsonObject f(file, "Uniswap 的节点文件");
        const json& nodes = f.need("nodes");
        f.done();
        c.nodes.clear();
        if (nodes.is_array())
            for (const json& n : nodes)
                if (n.is_string())
                    c.nodes.push_back(n);
        if (c.nodes.empty() || c.nodes.size() != nodes.size())
            bad_config("Uniswap 的节点文件", "nodes 应该是非空的字符串数组");
    }
    if (o.find("journal_dir") || !accounts.empty())
        c.journal_dir = o.text("journal_dir");
    o.fixed("max_funds", c.max_funds);
    auto units = [&](const char* key, std::uint64_t& out) {
        std::int64_t v = static_cast<std::int64_t>(out);
        o.integer(key, v, 1, INT64_MAX);
        out = static_cast<std::uint64_t>(v);
    };
    units("max_allowance_quote_units", c.max_allowance_quote);
    units("max_gas_fee_wei", c.max_gas_fee_wei);
    o.integer("calls_per_second", c.calls_per_second, 1, 1000);
    o.done();
    for (const AccountOptions& a : accounts) {
        JsonObject x(a.options, where(a));
        const json secret = read_secret(x.text("credentials_file"));
        x.done();
        JsonObject s(secret, where(a) + " 的凭证文件");
        c.accounts.push_back({.account_id = a.account_id, .private_key = s.text("private_key")});
        s.done();
    }
    return c;
}

} // namespace quant::app

#pragma once

// 本机假交易所：REST 和 WebSocket 在同一个端口上，和真的一样。跑在测试线程的 io_context 上，
// 网关跑在它自己的线程上。回答和推送的形状照 2026-12-23 在主网公开接口上看到的写。
//
// 每个交易请求都用官方的规则重算哈希、从签名恢复出 API 钱包的地址，认不出来就和真的一样拒绝。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include "fake_server.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/fixed.hpp"
#include "quant/evm/eip712.hpp"
#include "quant/evm/keccak.hpp"
#include "sign.hpp"

namespace quant::venues::hyperliquid::test {

using json = nlohmann::ordered_json;
namespace asio = boost::asio;
namespace beast = boost::beast;
using net::Stream;
using net::test::use_awaitable;

inline std::int64_t now_ms() {
    return core::utc_now_ns() / 1'000'000;
}

inline json position(const std::string& coin, const std::string& size, const std::string& pnl,
                     const std::string& margin = "cross") {
    return {{"type", "oneWay"},
            {"position",
             {{"coin", coin},
              {"szi", size},
              {"leverage", {{"type", margin}, {"value", 3}}},
              {"entryPx", "46000.12345678"},
              {"liquidationPx", "31000.55"},
              {"unrealizedPnl", pnl}}}};
}

class FakeExchange {
public:
    struct Reply {
        int status = 200;
        std::string body{};
        bool drop = false; // 收下请求，不回答就断开
    };
    struct User {
        std::vector<json> orders; // {order, status, statusTimestamp}
        std::vector<json> fills;
        json positions = json::array();
        std::string equity = "1000.5", maint = "3.25";
        std::int64_t leverage = 3;
        std::string margin_type = "cross", mode = "disabled";
        // 给了就按成交现算持仓和权益，不用上面写死的那几项：一开始的 BTC 持仓，5 位小数
        std::optional<std::int64_t> book;
    };
    static constexpr std::int64_t kMark = 463'675; // 就是 ctx 推的标记价格，1 位小数
    std::int64_t held(const std::string& user) const {
        std::int64_t n = *users.at(user).book;
        for (const auto& f : users.at(user).fills)
            n += (f["side"] == "B" ? 1 : -1) * *core::parse_fixed(f["sz"].get<std::string>(), 5);
        return n;
    }
    // 一开始的钱是 equity，之后每笔成交按标记价格算盈亏，再减手续费。
    core::Money money(const std::string& user) const {
        core::Money m = *core::parse_fixed(users.at(user).equity, core::kMoneyExp);
        for (const auto& f : users.at(user).fills) {
            const std::int64_t px = *core::parse_fixed(f["px"].get<std::string>(), 1),
                               n = *core::parse_fixed(f["sz"].get<std::string>(), 5);
            m += (f["side"] == "B" ? kMark - px : px - kMark) * n * (core::kMoneyOne / 1'000'000) -
                 *core::parse_fixed(f["fee"].get<std::string>(), core::kMoneyExp);
        }
        return m;
    }

    explicit FakeExchange(asio::io_context& io)
        : io_(io), server(io, nullptr, [this](Stream& s, int) { return serve(s); }) {}

    // 测试可以先看一眼请求，返回非空就用它当回答，不走下面的默认逻辑。
    std::function<std::optional<Reply>(const json& request)> hook;
    // 返回 true 时先压着这个请求不处理，过一会儿再问。参数是动作，或者查询的正文。
    std::function<bool(const json& request)> hold;
    // 返回 true 就拒绝这个订阅，参数是频道名。
    std::function<bool(const std::string& type)> deny;
    std::int64_t chain_ms = now_ms();
    std::optional<std::int64_t> rest_ms;       // REST 节点走到的时间，空就是没有落后
    std::int64_t settle_lag_ms = 0;            // 资金费结算之后过这么久才查得到
    std::map<std::string, User> users;         // 按查询地址
    std::map<std::string, std::string> agents; // API 钱包 → 主账户
    std::map<std::string, std::string> subs;   // 子账户 → 主账户
    std::set<std::int64_t> quiet;              // 没有成交的分钟（开盘毫秒）
    std::int64_t oldest_bar = 0;               // 比这更早的 K 线没有
    std::string more_coins;                    // 品种表里另外加的，例如 ,{"name":…}
    std::vector<json> actions;                 // 收到的全部交易动作，加上 user 和 expiresAfter
    std::vector<std::uint64_t> nonces;         // 每个 order 动作的编号
    std::vector<json> infos;                   // 收到的全部查询
    bool push_updates = true;                  // 关掉就只改状态、不推送

    int count(const std::string& type) const {
        return static_cast<int>(
            std::ranges::count_if(actions, [&](const json& a) { return a["type"] == type; }));
    }

    // ---- 行情 ----
    // 每分钟的价格都不同，漏一根、错一根都看得出来
    static std::int64_t close_of(std::int64_t open_ms) { return 46'000 + open_ms / 60'000 % 500; }
    // 还没走完的那一分钟，价格和量都和走完之后的不一样，误当成收盘的线就看得出来。
    json candle(const std::string& coin, std::int64_t open_ms,
                const char* partial = nullptr) const {
        std::int64_t from = open_ms;
        while (quiet.contains(from))
            from -= 60'000;
        const std::string c = std::to_string(close_of(from) + (partial ? 7 : 0)) + ".0";
        const bool flat = from != open_ms;
        return {{"t", open_ms},
                {"T", open_ms + 59'999},
                {"s", coin},
                {"i", "1m"},
                {"o", c},
                {"c", c},
                {"h", c},
                {"l", c},
                {"v", flat      ? "0.0"
                      : partial ? partial
                                : "1.5"},
                {"n", flat ? 0 : 7}};
    }
    void bbo(const std::string& coin = "BTC") {
        push("bbo", coin,
             {{"coin", coin},
              {"time", chain_ms},
              {"bbo",
               {{{"px", "46367.0"}, {"sz", "1.5"}, {"n", 3}},
                {{"px", "46368.0"}, {"sz", "0.25"}, {"n", 1}}}}});
    }
    void ctx(const std::string& coin = "BTC") {
        push("activeAssetCtx", coin,
             {{"coin", coin},
              {"ctx",
               {{"funding", "0.0000044917"},
                {"openInterest", "1.0"},
                {"oraclePx", "46370.0"},
                {"markPx", "46367.5"},
                {"midPx", "46367.5"}}}});
    }

    // ---- 账户 ----
    json* order(const std::string& user, const std::string& cloid) {
        for (auto& o : users.at(user).orders)
            if (o["order"].value("cloid", "") == cloid)
                return &o;
        return nullptr;
    }
    // 撮合一笔。真的交易所也是先推成交、再推订单状态。
    void fill(const std::string& user, const std::string& cloid, const std::string& size,
              bool maker = true) {
        json& o = *order(user, cloid);
        const std::int64_t left = *core::parse_fixed(o["order"]["sz"].get<std::string>(), 5) -
                                  *core::parse_fixed(size, 5);
        o["order"]["sz"] = core::format_fixed(left, 5);
        json f{{"coin", o["order"]["coin"]},
               {"px", o["order"]["limitPx"]},
               {"sz", size},
               {"side", o["order"]["side"]},
               {"time", now_ms()},
               {"startPosition", "0.0"},
               {"dir", "Open Long"},
               {"closedPnl", "0.0"},
               {"hash", "0x00"},
               {"oid", o["order"]["oid"]},
               {"crossed", !maker},
               {"fee", "0.013911"},
               {"tid", ++last_tid_},
               {"cloid", cloid},
               {"feeToken", "USDC"},
               {"twapId", nullptr}};
        users.at(user).fills.push_back(f);
        push_fills(user, json::array({f}));
        if (left == 0)
            finish(user, o, "filled");
    }
    void push_fills(const std::string& user, json fills, bool snapshot = false) {
        json d{{"user", user}, {"fills", std::move(fills)}};
        if (snapshot)
            d["isSnapshot"] = true;
        push("userFills", user, d);
    }
    void finish(const std::string& user, json& o, const std::string& status) {
        o["status"] = status;
        o["statusTimestamp"] = now_ms();
        push_order(user, o);
    }
    void push_order(const std::string& user, json o) {
        o["order"].erase("reduceOnly"); // 推送里没有这个字段，查单才有
        push("orderUpdates", user, json::array({o}));
    }

    // ---- 连接 ----
    // channel 是哪个频道，key 是品种或者账户。没订阅的连接收不到。
    void push(const std::string& channel, const std::string& key, const json& data) {
        if (!push_updates)
            return;
        for (const auto& s : sessions_)
            if (s->subs.contains(channel + "/" + key))
                s->send(json{{"channel", channel}, {"data", data}}.dump());
    }
    void push_raw(const std::string& channel, const std::string& key, const std::string& text) {
        for (const auto& s : sessions_)
            if (s->subs.contains(channel + "/" + key))
                s->send(text);
    }
    int subscribed(const std::string& channel, const std::string& key) const {
        return static_cast<int>(std::ranges::count_if(
            sessions_, [&](const auto& s) { return s->subs.contains(channel + "/" + key); }));
    }
    int pings(const std::string& channel, const std::string& key) const {
        int n = 0;
        for (const auto& s : sessions_)
            if (s->subs.contains(channel + "/" + key))
                n += s->pings;
        return n;
    }
    void drop(const std::string& channel, const std::string& key) {
        for (const auto& s : std::vector(sessions_))
            if (s->subs.contains(channel + "/" + key))
                s->close();
    }

private:
    using Ws = beast::websocket::stream<Stream>;
    struct Session {
        Ws ws;
        asio::steady_timer wake;
        std::deque<std::string> out;
        std::set<std::string> subs;
        int pings = 0;
        bool closed = false;
        Session(Stream s, asio::io_context& io) : ws(std::move(s)), wake(io) {}
        void send(std::string text) {
            out.push_back(std::move(text));
            wake.cancel();
        }
        void close() {
            closed = true;
            ws.next_layer().close();
            wake.cancel();
        }
    };

    asio::awaitable<void> serve(Stream& s) {
        beast::flat_buffer buffer;
        for (;;) {
            beast::http::request<beast::http::string_body> req;
            co_await beast::http::async_read(s, buffer, req, use_awaitable);
            if (beast::websocket::is_upgrade(req)) {
                co_await serve_ws(std::move(s), std::move(req));
                co_return;
            }
            const json body = json::parse(req.body());
            while (hold && hold(body.contains("action") ? body["action"] : body)) {
                asio::steady_timer pause(io_, std::chrono::milliseconds(1));
                co_await pause.async_wait(use_awaitable);
            }
            const Reply r = answer(std::string(req.target()), body);
            if (r.drop)
                co_return;
            beast::http::response<beast::http::string_body> res{
                static_cast<beast::http::status>(r.status), req.version()};
            res.keep_alive(req.keep_alive());
            res.body() = r.body;
            res.prepare_payload();
            co_await beast::http::async_write(s, res, use_awaitable);
        }
    }
    asio::awaitable<void> serve_ws(Stream s,
                                   beast::http::request<beast::http::string_body> upgrade) {
        auto session = std::make_shared<Session>(std::move(s), io_);
        co_await session->ws.async_accept(upgrade, use_awaitable);
        sessions_.push_back(session);
        asio::co_spawn(io_, write_loop(session), asio::detached);
        try {
            for (;;) {
                beast::flat_buffer b;
                co_await session->ws.async_read(b, use_awaitable);
                const json m = json::parse(beast::buffers_to_string(b.data()));
                if (m["method"] == "ping") {
                    ++session->pings;
                    session->send(R"({"channel":"pong"})");
                    continue;
                }
                const json& sub = m["subscription"];
                const std::string type = sub["type"],
                                  key = sub.contains("user") ? sub["user"] : sub["coin"];
                if (deny && deny(type)) {
                    session->send(json{{"channel", "error"},
                                       {"data", "Cannot track more than 10 total users."}}
                                      .dump());
                    continue;
                }
                session->subs.insert(type + "/" + key);
                session->send(json{{"channel", "subscriptionResponse"}, {"data", m}}.dump());
                if (type == "userFills") {
                    json last = json::array(); // 实测只给最近 30 笔
                    const auto& all = users.at(key).fills;
                    for (std::size_t i = all.size() > 30 ? all.size() - 30 : 0; i < all.size(); ++i)
                        last.push_back(all[i]);
                    session->send(
                        json{{"channel", "userFills"},
                             {"data", {{"isSnapshot", true}, {"user", key}, {"fills", last}}}}
                            .dump());
                }
            }
        } catch (const boost::system::system_error&) {
            // 客户端断开了
        }
        session->close();
        std::erase(sessions_, session);
    }
    static asio::awaitable<void> write_loop(std::shared_ptr<Session> s) {
        while (!s->closed) {
            net::error_code ec;
            if (s->out.empty()) {
                s->wake.expires_at(asio::steady_timer::time_point::max());
                co_await s->wake.async_wait(asio::redirect_error(use_awaitable, ec));
                continue;
            }
            const std::string text = std::move(s->out.front());
            s->out.pop_front();
            co_await s->ws.async_write(asio::buffer(text), asio::redirect_error(use_awaitable, ec));
            if (ec)
                co_return;
        }
    }

    Reply answer(const std::string& target, json body) {
        const bool trade = target == "/exchange";
        json action;
        if (trade) {
            action = body["action"];
            action["user"] = user_of(body);
            action["expiresAfter"] = body["expiresAfter"];
            actions.push_back(action);
            if (action["type"] == "order")
                nonces.push_back(body["nonce"]);
        } else {
            infos.push_back(body);
        }
        const json& request = trade ? action : body;
        if (hook)
            if (auto r = hook(request))
                return *r;
        return {.body = trade ? trade_reply(request) : info_reply(request)};
    }

    std::string user_of(const json& body) const {
        std::optional<evm::Address> vault;
        std::optional<std::int64_t> expires;
        if (!body["vaultAddress"].is_null())
            vault = evm::Address::parse(body["vaultAddress"].get<std::string>());
        if (!body["expiresAfter"].is_null())
            expires = body["expiresAfter"].get<std::int64_t>();
        const auto digest = evm::typed_data_hash(
            evm::domain_separator({"Exchange", "1", 1337, {}}),
            evm::hash_struct("Agent(string source,bytes32 connectionId)",
                             {evm::keccak256(std::string_view("b")),
                              action_hash(body["action"], body["nonce"], vault, expires)}));
        const auto& sig = body["signature"];
        const auto signer = evm::recover(
            digest,
            evm::Signature::from_vrs(sig["v"], evm::U256::from_hex(sig["r"].get<std::string>()),
                                     evm::U256::from_hex(sig["s"].get<std::string>())));
        auto it = agents.find(evm::to_hex(signer.bytes));
        if (it == agents.end())
            return "";
        return vault ? evm::to_hex(vault->bytes) : it->second;
    }

    static std::string ok(json statuses) {
        return json{
            {"status", "ok"},
            {"response", {{"type", "order"}, {"data", {{"statuses", std::move(statuses)}}}}}}
            .dump();
    }
    std::string trade_reply(const json& a) {
        const std::string user = a["user"], type = a["type"];
        if (!users.contains(user))
            return R"({"status":"err","response":"User or API Wallet does not exist."})";
        if (type == "scheduleCancel")
            return R"({"status":"ok","response":{"type":"default"}})";
        json statuses = json::array();
        if (type == "order") {
            for (const auto& o : a["orders"])
                statuses.push_back(place(user, o));
            return ok(statuses);
        }
        for (const auto& c : a["cancels"]) {
            json* found = nullptr;
            for (auto& o : users.at(user).orders)
                if (type == "cancel"
                        ? o["order"]["oid"] == c["o"]
                        : o["order"].value("cloid", "") == c["cloid"].get<std::string>())
                    found = &o;
            if (found && (*found)["status"] == "open") {
                finish(user, *found, "canceled");
                statuses.push_back("success");
            } else {
                statuses.push_back(
                    {{"error", "Order was never placed, already canceled, or filled. "
                               "asset=0"}});
            }
        }
        return ok(statuses);
    }
    json place(const std::string& user, const json& o) {
        static const char* const coins[] = {"BTC", "ETH", "SOL"};
        json r{{"coin", coins[o["a"].get<std::size_t>()]},
               {"side", o["b"].get<bool>() ? "B" : "A"},
               {"limitPx", o["p"]},
               {"sz", o["s"]},
               {"oid", ++last_oid_},
               {"timestamp", now_ms()},
               {"origSz", o["s"]},
               {"reduceOnly", o["r"]}};
        const std::string cloid = o.value("c", "");
        if (!cloid.empty())
            r["cloid"] = cloid;
        users.at(user).orders.push_back(
            {{"order", r}, {"status", "open"}, {"statusTimestamp", now_ms()}});
        if (o["t"]["limit"]["tif"] == "Ioc") {
            if (!cloid.empty())
                fill(user, cloid, o["s"], false);
            return {{"filled", {{"totalSz", o["s"]}, {"avgPx", o["p"]}, {"oid", last_oid_}}}};
        }
        finish(user, users.at(user).orders.back(), "open");
        return {{"resting", {{"oid", last_oid_}}}};
    }

    std::string info_reply(const json& q) {
        const std::string type = q["type"];
        if (type == "meta")
            return std::string(R"({"universe":[{"name":"BTC","szDecimals":5,"maxLeverage":40},)"
                               R"({"name":"ETH","szDecimals":4,"maxLeverage":25},)"
                               R"({"name":"SOL","szDecimals":2,"maxLeverage":20})") +
                   more_coins + "]}";
        if (type == "candleSnapshot") {
            const json& req = q["req"];
            const std::int64_t minute = 60'000,
                               newest = rest_ms.value_or(chain_ms) / minute * minute;
            json out = json::array();
            std::int64_t last = newest; // 末尾没有成交的分钟，真的交易所要等下一笔成交才补
            while (quiet.contains(last))
                last -= minute;
            for (std::int64_t t = std::max(req["startTime"].get<std::int64_t>(), oldest_bar);
                 t <= std::min(req["endTime"].get<std::int64_t>(), last); t += minute)
                out.push_back(candle(req["coin"], t, t == newest ? "0.3" : nullptr));
            return out.dump();
        }
        if (type == "fundingHistory") {
            json out = json::array();
            for (std::int64_t t = q["startTime"]; t <= chain_ms - settle_lag_ms; t += 3'600'000)
                out.push_back({{"coin", q["coin"]},
                               {"fundingRate", "0.0000125"},
                               {"premium", "0.0"},
                               {"time", t + 43}});
            return out.dump();
        }
        if (type == "l2Book")
            return json{{"coin", q["coin"]},
                        {"time", chain_ms},
                        {"levels",
                         {{{{"px", "46367.0"}, {"sz", "1.5"}, {"n", 3}}},
                          {{{"px", "46368.0"}, {"sz", "0.25"}, {"n", 1}}}}}}
                .dump();
        const std::string user = q["user"];
        if (type == "userRole") {
            if (agents.contains(user))
                return json{{"role", "agent"}, {"data", {{"user", agents.at(user)}}}}.dump();
            if (subs.contains(user))
                return json{{"role", "subAccount"}, {"data", {{"master", subs.at(user)}}}}.dump();
            return users.contains(user) ? R"({"role":"user"})" : R"({"role":"missing"})";
        }
        const User& u = users.at(user);
        if (type == "userAbstraction")
            return json(u.mode).dump();
        if (type == "activeAssetData")
            return json{{"user", user},
                        {"coin", q["coin"]},
                        {"leverage", {{"type", u.margin_type}, {"value", u.leverage}}}}
                .dump();
        if (type == "userRateLimit")
            return R"({"cumVlm":"5.0","nRequestsUsed":10,"nRequestsCap":10005,"nRequestsSurplus":0})";
        if (type == "clearinghouseState" && u.book) {
            json list = json::array();
            if (const std::int64_t n = held(user); n != 0)
                list.push_back(position("BTC", core::format_fixed(n, 5), "0.0"));
            return json{{"marginSummary",
                         {{"accountValue", core::format_fixed(money(user), core::kMoneyExp)}}},
                        {"crossMaintenanceMarginUsed", "0.0"},
                        {"assetPositions", list},
                        {"time", now_ms()}}
                .dump();
        }
        if (type == "clearinghouseState")
            return json{{"marginSummary", {{"accountValue", u.equity}}},
                        {"crossMaintenanceMarginUsed", u.maint},
                        {"assetPositions", u.positions},
                        {"time", now_ms()}}
                .dump();
        if (type == "openOrders") {
            json out = json::array();
            for (const auto& o : u.orders)
                if (o["status"] == "open")
                    out.push_back(o["order"]);
            return out.dump();
        }
        if (type == "orderStatus") {
            for (const auto& o : u.orders)
                if (o["order"].value("cloid", "") == q["oid"].get<std::string>())
                    return json{{"status", "order"}, {"order", o}}.dump();
            return R"({"status":"unknownOid"})";
        }
        if (type == "userFillsByTime") {
            json out = json::array();
            for (const auto& f : u.fills)
                if (f["time"] >= q["startTime"] && out.size() < 2000)
                    out.push_back(f);
            return out.dump();
        }
        ADD_FAILURE() << "没有准备这个查询：" << type;
        return "null";
    }

    asio::io_context& io_;
    std::vector<std::shared_ptr<Session>> sessions_;
    std::uint64_t last_oid_ = 1000, last_tid_ = 5000;

public:
    net::test::Server server;
};

} // namespace quant::venues::hyperliquid::test

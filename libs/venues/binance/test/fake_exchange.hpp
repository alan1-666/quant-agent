#pragma once

// 本机的假币安：REST、行情流、用户数据流、下单用的 WebSocket API，都在一个明文端口上。
// 跑在测试线程的 io_context 里，网关在自己的线程上连过来，所以这里的状态不用加锁。
//
// 每个带签名的请求都验签名、Key 和时间戳，和真的一样。应答的字段照官方文档抄，
// 只留解析用得到的。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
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
#include "quant/core/refdata.hpp"
#include "quant/venues/binance/parser.hpp"

namespace quant::venues::binance::test {

namespace asio = boost::asio;
namespace http = boost::beast::http;
namespace websocket = boost::beast::websocket;
using net::Stream;
using net::test::use_awaitable;
using nlohmann::json;

inline constexpr std::int64_t kMin = 60'000'000'000;

inline core::Instrument btc() {
    return {.id = 1,
            .venue = "binance_um",
            .symbol = "BTCUSDT",
            .kind = core::Kind::Perp,
            .price_exp = 2,
            .qty_exp = 3,
            .tick = 10,
            .lot = 1,
            .min_notional = 50 * core::kMoneyOne,
            .maker_fee = 20'000,
            .taker_fee = 50'000};
}
inline core::Instrument eth() {
    core::Instrument in = btc();
    in.id = 2;
    in.symbol = "ETHUSDT";
    in.tick = 1;
    return in;
}

struct Req {
    std::string method, path; // WebSocket API 的请求也换算成 REST 的方法和路径
    std::map<std::string, std::string> params;
    std::string key;
    int account = -1;
    bool ws = false;
    int conn = 0;
    std::string get(const std::string& k) const {
        const auto it = params.find(k);
        return it == params.end() ? "" : it->second;
    }
};

struct Reply {
    int status = 200;
    std::string body = "{}";
    std::vector<std::pair<std::string, std::string>> headers{};
    bool drop = false; // 不回，直接断开
    bool hold = false; // 不回，一直晾着
};
inline Reply error(int status, int code, const std::string& msg = "no") {
    return {.status = status, .body = json{{"code", code}, {"msg", msg}}.dump()};
}

struct FakeOrder {
    int account;
    std::int64_t id;
    std::string cl_id, symbol, side, tif, reduce_only;
    std::int64_t price, qty, executed = 0;
    std::string status = "NEW";
    bool open() const { return status == "NEW" || status == "PARTIALLY_FILLED"; }
};
struct FakeTrade {
    int account;
    std::int64_t id, order_id;
    std::string symbol, side;
    std::int64_t price, qty;
    std::string fee, asset;
    bool maker;
};

class FakeExchange {
public:
    explicit FakeExchange(asio::io_context& io)
        : io_(io), server_(io, nullptr, [this](Stream& s, int n) { return serve(s, n); }) {}

    net::Endpoint endpoint() const { return server_.endpoint(); }

    // ---- 可以拨动的开关 ----
    struct User {
        std::string key, secret, listen_key{}; // listen_key 空 = 没建过，或者过期了
        json config{{"canTrade", true}, {"dualSidePosition", false}, {"multiAssetsMargin", false}};
        std::string margin = "CROSSED";
        int leverage = 5;
        bool fee_burn = false;
        json positions = json::array();
        std::string wallet = "1000.00000000", equity = "1010.50000000", maint = "3.20000000";
        std::set<std::string> live_streams{}; // 收得到推送的 listenKey
        // 给了就按成交现算持仓和权益，不用上面写死的那几项：品种 → 一开始的持仓
        std::optional<std::map<std::string, std::int64_t>> book{};
    };
    std::vector<User> users{{.key = "keyAAAA1111", .secret = "secretAAAA1111"},
                            {.key = "keyBBBB2222", .secret = "secretBBBB2222"}};
    std::vector<FakeOrder> orders;
    std::vector<FakeTrade> trades;
    std::vector<Req> log;
    std::int64_t skew_ns = 0;         // 币安的钟比本机快多少
    std::int64_t listed_from = 0;     // 这之前没有 K 线
    std::set<std::int64_t> bar_holes; // 这几分钟没有 K 线
    json funding = json::array();
    std::string fee_asset = "USDT";
    bool ioc_fills = true;  // IOC 来了就全部成交
    bool mute_user = false; // 用户数据流不推送
    bool refuse_user_stream = false;
    int user_stream_refused = 0;
    bool refuse_dead_keys = false; // 真的币安让过期的 key 连上，只是没有数据；这里可以改成不让连
    std::vector<std::string> symbols{"BTCUSDT", "ETHUSDT", "XRPUSDT"};
    json ws_limits = json::array(); // WebSocket API 的应答里再带上这些已用次数
    // REST 的应答晚这么久才回，请求在到的时候就执行了
    std::function<std::chrono::milliseconds(const Req&)> latency;
    // 先看这里：返回了就用它，不执行请求。after 是执行完了再换掉应答。
    std::function<std::optional<Reply>(const Req&)> before, after;

    int count(const std::string& method, const std::string& path, int account = -1) const {
        return static_cast<int>(std::count_if(log.begin(), log.end(), [&](const Req& r) {
            return r.method == method && r.path == path && (account < 0 || r.account == account);
        }));
    }
    int placed() const { return count("POST", "/fapi/v1/order"); }

    // 每一分钟的内容由开盘时间决定，REST 和推送给的一样，跑多久、几点跑都能核对。
    static core::Kline bar(std::uint32_t id, std::int64_t open_ns) {
        const std::int64_t base = 100'000 + (open_ns / kMin) % 1000 * 10 + id;
        core::Kline k{.open_time_ns = open_ns, .instrument_id = id};
        k.open = base;
        k.high = base + 50;
        k.low = base - 50;
        k.close = base + 5;
        k.volume = 1000 + (open_ns / kMin) % 7;
        return k;
    }

    // ---- 推送 ----
    std::size_t streams(const std::string& prefix) const {
        return static_cast<std::size_t>(
            std::count_if(sessions_.begin(), sessions_.end(),
                          [&](const auto& s) { return s->target.starts_with(prefix); }));
    }
    void push(const std::string& prefix, const std::string& text) {
        for (const auto& s : sessions_)
            if (s->target.starts_with(prefix))
                write(s, text);
    }
    void kill(const std::string& prefix) {
        for (const auto& s : sessions_)
            if (s->target.starts_with(prefix))
                s->ws.next_layer().close();
    }
    // 整个连不上了：REST 的连接全断，新的也不接。
    void go_dark() {
        server_.close();
        for (Stream* s : *http_)
            s->close();
    }
    void push_market(const std::string& path, const std::string& name, const json& data) {
        push(path + "/stream", json{{"stream", name}, {"data", data}}.dump());
    }
    void push_bbo(const std::string& symbol, const char* bid, const char* ask,
                  std::int64_t ms = 0) {
        push_market("/public", "x@bookTicker",
                    {{"e", "bookTicker"},
                     {"s", symbol},
                     {"b", bid},
                     {"B", "1.5"},
                     {"a", ask},
                     {"A", "2"},
                     {"T", ms ? ms : now_ms()},
                     {"E", ms ? ms : now_ms()}});
    }
    void push_bar(std::uint32_t id, std::int64_t open_ns, bool closed = true) {
        const core::Kline k = bar(id, open_ns);
        const std::string s = id == 1 ? "BTCUSDT" : "ETHUSDT";
        push_market("/market", "x@kline_1m",
                    {{"e", "kline"},
                     {"E", open_ns / 1'000'000 + 60'100},
                     {"s", s},
                     {"k",
                      {{"t", open_ns / 1'000'000},
                       {"T", open_ns / 1'000'000 + 59'999},
                       {"s", s},
                       {"i", "1m"},
                       {"o", px(k.open)},
                       {"c", px(k.close)},
                       {"h", px(k.high)},
                       {"l", px(k.low)},
                       {"v", qty(k.volume)},
                       {"x", closed}}}});
    }
    void push_mark(const std::string& symbol, std::int64_t ms, std::int64_t next_ms) {
        push_market("/market", "x@markPrice@1s",
                    {{"e", "markPriceUpdate"},
                     {"E", ms},
                     {"s", symbol},
                     {"p", "1000.12500000"},
                     {"i", "1000.00400000"},
                     {"P", "1000.00000000"},
                     {"r", "0.00010000"},
                     {"T", next_ms}});
    }
    // 结算过一次，rate 是 10^-8。按时间先后加。
    void settle_funding(const std::string& symbol, std::int64_t ms, std::int64_t rate) {
        funding.push_back({{"symbol", symbol},
                           {"fundingTime", ms + 3}, // 真的也会晚几毫秒
                           {"fundingRate", core::format_fixed(rate, core::kMoneyExp)},
                           {"markPrice", "1001.23456789"}});
    }
    void push_user(int account, const json& event) {
        for (const auto& s : sessions_)
            if (users[at(account)].live_streams.contains(tail(s->target)))
                write(s, event.dump());
    }

    // ---- 记账 ----
    static constexpr std::int64_t kMark = 100'010; // 和下面推的标记价格差不多
    std::int64_t position(int account, const std::string& symbol) const {
        const auto& start = *users[at(account)].book;
        const auto it = start.find(symbol);
        std::int64_t n = it == start.end() ? 0 : it->second;
        for (const auto& t : trades)
            if (t.account == account && t.symbol == symbol)
                n += t.side == "BUY" ? t.qty : -t.qty;
        return n;
    }
    // 一开始的钱是 wallet，之后每笔成交按标记价格算盈亏，再减手续费。
    core::Money money(int account) const {
        core::Money m = core::parse_fixed(users[at(account)].wallet, core::kMoneyExp).value();
        for (const auto& t : trades)
            if (t.account == account)
                m += (t.side == "BUY" ? kMark - t.price : t.price - kMark) * t.qty *
                         (core::kMoneyOne / 100'000) -
                     core::parse_fixed(t.fee, core::kMoneyExp).value();
        return m;
    }

    // ---- 撮合 ----
    FakeOrder& find(const std::string& cl_id) {
        for (auto& o : orders)
            if (o.cl_id == cl_id)
                return o;
        throw std::runtime_error("假交易所没有这张单 " + cl_id);
    }
    void fill(FakeOrder& o, std::int64_t n, bool maker = true) {
        o.executed += n;
        o.status = o.executed == o.qty ? "FILLED" : "PARTIALLY_FILLED";
        trades.push_back({.account = o.account,
                          .id = static_cast<std::int64_t>(trades.size()) + 500,
                          .order_id = o.id,
                          .symbol = o.symbol,
                          .side = o.side,
                          .price = o.price,
                          .qty = n,
                          .fee = "0.01230000",
                          .asset = fee_asset,
                          .maker = maker});
        push_order(o, "TRADE", &trades.back());
    }
    void cancel(FakeOrder& o) {
        o.status = "CANCELED";
        push_order(o, "CANCELED");
    }
    json order_event(const FakeOrder& o, const std::string& what, const FakeTrade* t) const {
        json j{{"s", o.symbol},
               {"c", o.cl_id},
               {"S", o.side},
               {"o", "LIMIT"},
               {"f", o.tif},
               {"q", qty(o.qty)},
               {"p", px(o.price)},
               {"x", what},
               {"X", o.status},
               {"i", o.id},
               {"l", qty(t ? t->qty : 0)},
               {"z", qty(o.executed)},
               {"L", px(t ? t->price : 0)},
               {"T", now_ms()},
               {"t", t ? t->id : 0},
               {"m", t && t->maker}};
        if (t) {
            j["n"] = t->fee;
            j["N"] = t->asset;
        }
        return {{"e", "ORDER_TRADE_UPDATE"}, {"E", now_ms()}, {"T", now_ms()}, {"o", j}};
    }
    void push_order(const FakeOrder& o, const std::string& what, const FakeTrade* t = nullptr) {
        if (!mute_user)
            push_user(o.account, order_event(o, what, t));
    }

    std::int64_t now_ms() const { return (core::utc_now_ns() + skew_ns) / 1'000'000; }
    static std::string px(std::int64_t v) { return core::format_fixed(v, 2); }
    static std::string qty(std::int64_t v) { return core::format_fixed(v, 3); }

private:
    using WsStream = websocket::stream<Stream>;
    struct Session {
        WsStream ws;
        std::string target;
        std::deque<std::string> out{};
        bool writing = false;
        explicit Session(Stream s, std::string t) : ws(std::move(s)), target(std::move(t)) {}
    };
    static std::size_t at(int i) { return static_cast<std::size_t>(i); }
    static std::string tail(const std::string& s) { return s.substr(s.rfind('/') + 1); }

    void write(const std::shared_ptr<Session>& s, std::string text) {
        s->out.push_back(std::move(text));
        if (s->writing)
            return;
        s->writing = true;
        asio::co_spawn(
            io_,
            [s]() -> asio::awaitable<void> {
                try {
                    while (!s->out.empty()) {
                        co_await s->ws.async_write(asio::buffer(s->out.front()), use_awaitable);
                        s->out.pop_front();
                    }
                } catch (const boost::system::system_error&) { // 对方断了
                    s->out.clear();
                }
                s->writing = false;
            },
            asio::detached);
    }

    static void parse_query(const std::string& q, std::map<std::string, std::string>& out) {
        for (std::size_t i = 0; i < q.size();) {
            const std::size_t end = std::min(q.find('&', i), q.size()), eq = q.find('=', i);
            out[q.substr(i, eq - i)] = q.substr(eq + 1, end - eq - 1);
            i = end + 1;
        }
    }

    // 协程可能在这个对象析构之后才跟着 io_context 一起销毁，所以集合要共同持有。
    using Open = std::shared_ptr<std::set<Stream*>>;
    struct Tracked {
        Open open;
        Stream* s;
        Tracked(Open all, Stream* one) : open(std::move(all)), s(one) { open->insert(s); }
        ~Tracked() { open->erase(s); }
        Tracked(const Tracked&) = delete;
        Tracked& operator=(const Tracked&) = delete;
    };

    asio::awaitable<void> serve(Stream& s, int n) {
        const Tracked tracked(http_, &s);
        boost::beast::flat_buffer buf;
        for (;;) {
            http::request<http::string_body> m;
            co_await http::async_read(s, buf, m, use_awaitable);
            const std::string target(m.target());
            if (websocket::is_upgrade(m)) {
                co_await serve_ws(s, std::move(m), target, n);
                co_return;
            }
            Req r{.method = std::string(m.method_string()),
                  .path = target.substr(0, target.find('?')),
                  .params = {},
                  .key = std::string(m["X-MBX-APIKEY"]),
                  .conn = n};
            const std::string query =
                target.size() > r.path.size() ? target.substr(r.path.size() + 1) : "";
            parse_query(query, r.params);
            const Reply reply = answer(r, query.substr(0, query.find("&signature=")));
            if (reply.drop)
                co_return;
            if (reply.hold)
                co_await pause(std::chrono::hours(1));
            if (latency)
                co_await pause(latency(r));
            http::response<http::string_body> resp{static_cast<http::status>(reply.status), 11};
            for (const auto& [k, v] : reply.headers)
                resp.set(k, v);
            resp.body() = reply.body;
            resp.prepare_payload();
            co_await http::async_write(s, resp, use_awaitable);
        }
    }

    asio::awaitable<void> pause(std::chrono::milliseconds d) {
        asio::steady_timer t(io_, d);
        co_await t.async_wait(use_awaitable);
    }

    asio::awaitable<void> serve_ws(Stream& s, http::request<http::string_body> up,
                                   std::string target, int n) {
        const bool dead = std::none_of(users.begin(), users.end(), [&](const User& u) {
            return u.live_streams.contains(tail(target));
        });
        if (target.starts_with("/private") && (refuse_user_stream || (refuse_dead_keys && dead))) {
            ++user_stream_refused;
            co_return;
        }
        auto session = std::make_shared<Session>(std::move(s), target);
        co_await session->ws.async_accept(up, use_awaitable);
        sessions_.push_back(session);
        try {
            for (;;) {
                boost::beast::flat_buffer b;
                co_await session->ws.async_read(b, use_awaitable);
                on_ws_api(session, json::parse(boost::beast::buffers_to_string(b.data())), n);
            }
        } catch (const boost::system::system_error&) {
            std::erase(sessions_, session);
        }
    }

    void on_ws_api(const std::shared_ptr<Session>& s, const json& j, int n) {
        EXPECT_EQ(s->target, "/ws-fapi/v1");
        const std::string method = j.at("method");
        Req r{.method = method == "order.place" ? "POST" : "DELETE",
              .path = "/fapi/v1/order",
              .params = {},
              .key = j.at("params").at("apiKey"),
              .ws = true,
              .conn = n};
        std::string payload;
        for (const auto& [k, v] : j.at("params").items()) { // 按名字排好序的
            r.params[k] = v.is_string() ? v.get<std::string>() : v.dump();
            if (k != "signature")
                payload += (payload.empty() ? "" : "&") + k + "=" + r.params[k];
        }
        const Reply reply = answer(r, payload);
        if (reply.drop)
            return s->ws.next_layer().close();
        if (reply.hold)
            return;
        const json body = json::parse(reply.body, nullptr, false);
        json limits = ws_limits;
        limits.push_back({{"rateLimitType", "REQUEST_WEIGHT"},
                          {"interval", "MINUTE"},
                          {"intervalNum", 1},
                          {"limit", 2400},
                          {"count", 1}});
        json out{{"id", j.at("id")}, {"status", reply.status}, {"rateLimits", limits}};
        out[reply.status == 200 ? "result" : "error"] = body;
        write(s, out.dump());
    }

    Reply answer(Req& r, const std::string& payload) {
        for (std::size_t i = 0; i < users.size(); ++i)
            if (!r.key.empty() && users[i].key == r.key)
                r.account = static_cast<int>(i);
        log.push_back(r);
        if (before)
            if (auto reply = before(r))
                return *reply;
        Reply reply = run(r, payload);
        if (after)
            if (auto other = after(r))
                return *other;
        return reply;
    }

    Reply run(const Req& r, const std::string& payload) {
        if (r.path == "/fapi/v1/time")
            return {.body = json{{"serverTime", now_ms()}}.dump()};
        if (r.path == "/fapi/v1/klines")
            return klines(r);
        if (r.path == "/fapi/v1/fundingRate") {
            json out = json::array();
            for (const auto& f : funding)
                if (f.at("symbol") == r.get("symbol") &&
                    f.at("fundingTime").get<std::int64_t>() >= std::stoll(r.get("startTime")) &&
                    out.size() < static_cast<std::size_t>(std::stoll(r.get("limit"))))
                    out.push_back(f);
            return {.body = out.dump()};
        }
        if (r.account < 0)
            return error(401, -2014);
        User& u = users[at(r.account)];
        if (r.path == "/fapi/v1/listenKey") {
            if (r.method != "POST")
                return error(404, 0);
            if (u.listen_key.empty()) {
                u.listen_key =
                    "listenKey" + std::to_string(r.account) + "x" + std::to_string(++next_listen_);
                u.live_streams = {u.listen_key};
            }
            return {.body = json{{"listenKey", u.listen_key}}.dump()};
        }
        if (r.get("signature") != sign(u.secret, payload))
            return error(400, -1022, "签名不对");
        const std::int64_t late = now_ms() - std::stoll(r.get("timestamp"));
        if (late > std::stoll(r.get("recvWindow")) || late <= -1000)
            return error(400, -1021, "时间戳不对");
        return signed_request(r, u);
    }

    Reply klines(const Req& r) const {
        json out = json::array();
        const std::int64_t end = std::stoll(r.get("endTime")) * 1'000'000;
        const auto limit = static_cast<std::size_t>(std::stoll(r.get("limit")));
        for (std::int64_t t = std::max<std::int64_t>(
                 (std::stoll(r.get("startTime")) * 1'000'000 + kMin - 1) / kMin * kMin,
                 listed_from);
             t <= end && out.size() < limit; t += kMin) {
            if (bar_holes.contains(t))
                continue;
            const core::Kline k = bar(r.get("symbol") == "BTCUSDT" ? 1 : 2, t);
            out.push_back({t / 1'000'000, px(k.open), px(k.high), px(k.low), px(k.close),
                           qty(k.volume), t / 1'000'000 + 59'999, "1.0", 10, "1", "1", "0"});
        }
        return {.body = out.dump()};
    }

    json order_json(const FakeOrder& o) const {
        return {{"symbol", o.symbol},    {"clientOrderId", o.cl_id},
                {"orderId", o.id},       {"side", o.side},
                {"status", o.status},    {"price", px(o.price)},
                {"origQty", qty(o.qty)}, {"executedQty", qty(o.executed)},
                {"updateTime", now_ms()}};
    }

    Reply signed_request(const Req& r, User& u) {
        const std::string& p = r.path;
        if (p == "/fapi/v1/accountConfig")
            return {.body = u.config.dump()};
        if (p == "/fapi/v1/feeBurn")
            return {.body = json{{"feeBurn", u.fee_burn}}.dump()};
        if (p == "/fapi/v1/symbolConfig") {
            json out = json::array();
            for (const auto& s : symbols)
                out.push_back({{"symbol", s}, {"marginType", u.margin}, {"leverage", u.leverage}});
            return {.body = out.dump()};
        }
        if (u.book && p == "/fapi/v3/positionRisk") {
            json out = json::array();
            for (const auto& s : symbols)
                if (const std::int64_t n = position(r.account, s); n != 0)
                    out.push_back({{"symbol", s},
                                   {"positionSide", "BOTH"},
                                   {"positionAmt", qty(n)},
                                   {"entryPrice", px(kMark)},
                                   {"markPrice", px(kMark)},
                                   {"liquidationPrice", "0"},
                                   {"notional", "0"}});
            return {.body = out.dump()};
        }
        if (u.book && p == "/fapi/v3/account") {
            const std::string m = core::format_fixed(money(r.account), core::kMoneyExp);
            return {.body = json{{"totalWalletBalance", m},
                                 {"totalMarginBalance", m},
                                 {"totalMaintMargin", "0"}}
                                .dump()};
        }
        if (p == "/fapi/v3/positionRisk")
            return {.body = u.positions.dump()};
        if (p == "/fapi/v3/account")
            return {.body = json{{"totalWalletBalance", u.wallet},
                                 {"totalMarginBalance", u.equity},
                                 {"totalMaintMargin", u.maint}}
                                .dump()};
        if (p == "/fapi/v1/countdownCancelAll")
            return {.body =
                        json{{"symbol", r.get("symbol")}, {"countdownTime", r.get("countdownTime")}}
                            .dump()};
        if (p == "/fapi/v1/openOrders") {
            json out = json::array();
            for (const auto& o : orders)
                if (o.account == r.account && o.open())
                    out.push_back(order_json(o));
            return {.body = out.dump()};
        }
        if (p == "/fapi/v1/allOpenOrders") {
            for (auto& o : orders)
                if (o.account == r.account && o.symbol == r.get("symbol") && o.open())
                    cancel(o);
            return {.body = R"({"code":200,"msg":"done"})"};
        }
        if (p == "/fapi/v1/userTrades") {
            json out = json::array();
            for (const auto& t : trades)
                if (t.account == r.account && t.symbol == r.get("symbol") &&
                    std::to_string(t.order_id) == r.get("orderId"))
                    out.push_back({{"symbol", t.symbol},
                                   {"id", t.id},
                                   {"orderId", t.order_id},
                                   {"side", t.side},
                                   {"price", px(t.price)},
                                   {"qty", qty(t.qty)},
                                   {"commission", t.fee},
                                   {"commissionAsset", t.asset},
                                   {"maker", t.maker},
                                   {"time", now_ms()}});
            return {.body = out.dump()};
        }
        if (p != "/fapi/v1/order")
            return error(404, 0);
        if (r.method == "POST")
            return place(r);
        for (auto& o : orders)
            if (o.account == r.account && o.symbol == r.get("symbol") &&
                o.cl_id == r.get("origClientOrderId")) {
                if (r.method == "DELETE") {
                    if (!o.open())
                        return error(400, -2011, "Unknown order sent.");
                    cancel(o);
                }
                return {.body = order_json(o).dump()};
            }
        return r.method == "DELETE" ? error(400, -2011, "Unknown order sent.")
                                    : error(400, -2013, "Order does not exist.");
    }

    Reply place(const Req& r) {
        for (const auto& o : orders)
            if (o.account == r.account && o.cl_id == r.get("newClientOrderId"))
                return error(400, -4116);
        orders.push_back({.account = r.account,
                          .id = 9000 + static_cast<std::int64_t>(orders.size()),
                          .cl_id = r.get("newClientOrderId"),
                          .symbol = r.get("symbol"),
                          .side = r.get("side"),
                          .tif = r.get("timeInForce"),
                          .reduce_only = r.get("reduceOnly"),
                          .price = core::parse_fixed(r.get("price"), 2).value(),
                          .qty = core::parse_fixed(r.get("quantity"), 3).value()});
        FakeOrder& o = orders.back();
        push_order(o, "NEW");
        if (o.tif == "IOC" && ioc_fills)
            fill(o, o.qty, false);
        else if (o.tif == "IOC") {
            o.status = "EXPIRED";
            push_order(o, "EXPIRED");
        }
        return {.body = order_json(o).dump()};
    }

    asio::io_context& io_;
    std::vector<std::shared_ptr<Session>> sessions_;
    Open http_ = std::make_shared<std::set<Stream*>>(); // 开着的 REST 连接
    int next_listen_ = 0;
    net::test::Server server_;
};

} // namespace quant::venues::binance::test

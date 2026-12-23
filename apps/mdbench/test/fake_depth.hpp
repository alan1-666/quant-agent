#pragma once

// 本机的假币安，只有增量深度用得到的那几个：品种信息、快照、推送。
// 自己维护一份真盘口，推送和快照都从它来，所以最后可以逐档核对录制程序的盘口。
// 更新编号和真的一样：全部品种共用一个计数器，一条增量盖住一段编号。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include "fake_server.hpp"
#include "quant/core/fixed.hpp"
#include "quant/md/book.hpp"

namespace quant::mdbench::test {

// 临时文件放哪。名字里带进程号：同一台机器上几个构建一起跑测试时，不会互相删掉对方的文件。
inline std::filesystem::path temp_path(const std::string& name) {
    return std::filesystem::path(testing::TempDir()) /
           ("mdbench-" + std::to_string(::getpid()) + "-" + name);
}

namespace asio = boost::asio;
namespace http = boost::beast::http;
namespace websocket = boost::beast::websocket;
using net::Stream;
using net::test::use_awaitable;
using nlohmann::json;

class FakeDepth {
public:
    struct Reply {
        int status = 200;
        std::string body{};
        std::vector<std::pair<std::string, std::string>> headers{};
    };
    struct Session {
        websocket::stream<Stream> ws;
        std::string target;
        std::deque<std::string> out{};
        bool writing = false;
        Session(Stream s, std::string t) : ws(std::move(s)), target(std::move(t)) {}
    };

    FakeDepth(asio::io_context& io, std::vector<std::string> names)
        : io_(io), server_(io, nullptr, [this](Stream& s, int) { return serve(s); }) {
        for (auto& n : names)
            books.emplace(std::move(n), Book{});
        for (auto& [name, b] : books)
            for (int i = 0; i < 40; ++i)
                change(name); // 开头就有内容
    }
    net::Endpoint endpoint() const { return server_.endpoint(); }

    struct Book {
        md::MapBook levels;
        std::int64_t last_id = 0, pushed_id = 0;             // 最近一次变化、最近一次推送到的编号
        std::map<std::int64_t, std::int64_t> bids{}, asks{}; // 还没推送的变化
        std::int64_t first_id = 0;                           // 这批变化的第一个编号
    };
    std::map<std::string, Book> books;
    std::vector<std::shared_ptr<Session>> sessions;
    std::vector<std::string> requests; // 收到的 REST 请求
    int used_weight = 0;
    // 返回了就用它当应答。
    std::function<std::optional<Reply>(const std::string& target)> before;
    std::map<std::string, std::string> stale; // 快照固定用这一份旧的
    // 返回 true 就不让这个网址的推送连上来。
    std::function<bool(const std::string& target)> refuse_stream;

    // 随便改一档。
    void change(const std::string& name) {
        Book& b = books.at(name);
        const bool buy = rng_() % 2 == 0;
        const auto away = static_cast<std::int64_t>(rng_() % 30);
        const std::int64_t price = buy ? 9'999 - away : 10'001 + away;
        const std::int64_t qty = rng_() % 3 == 0 ? 0 : static_cast<std::int64_t>(rng_() % 900 + 1);
        b.levels.set(buy ? core::Side::Buy : core::Side::Sell, price, qty);
        b.last_id = ++id_;
        if (b.first_id == 0)
            b.first_id = b.last_id;
        (buy ? b.bids : b.asks)[price] = qty;
    }
    // 把攒着的变化合成一条增量。send = false：这一条丢了。
    void push(const std::string& name, bool send = true) {
        Book& b = books.at(name);
        if (b.first_id == 0)
            return;
        const auto rows = [](const auto& side) {
            json out = json::array();
            for (const auto& [p, q] : side)
                out.push_back({core::format_fixed(p, 2), core::format_fixed(q, 3)});
            return out;
        };
        const json event{{"stream", "x@depth@100ms"},
                         {"data",
                          {{"e", "depthUpdate"},
                           {"E", ++clock_ms_},
                           {"T", clock_ms_},
                           {"s", name},
                           {"U", b.first_id},
                           {"u", b.last_id},
                           {"pu", b.pushed_id},
                           {"b", rows(b.bids)},
                           {"a", rows(b.asks)}}}};
        b.pushed_id = b.last_id;
        b.first_id = 0;
        b.bids.clear();
        b.asks.clear();
        if (send)
            for (const auto& s : sessions)
                if (carries(s->target, name))
                    write(s, event.dump());
    }
    std::string snapshot(const std::string& name, std::size_t limit = 1000) const {
        const Book& b = books.at(name);
        const auto rows = [&](core::Side side) {
            std::vector<md::Level> levels;
            b.levels.top(side, limit, levels);
            json out = json::array();
            for (const auto& l : levels)
                out.push_back({core::format_fixed(l.price, 2), core::format_fixed(l.qty, 3)});
            return out;
        };
        return json{{"lastUpdateId", b.last_id},
                    {"bids", rows(core::Side::Buy)},
                    {"asks", rows(core::Side::Sell)}}
            .dump();
    }
    std::size_t count(const std::string& part) const {
        return static_cast<std::size_t>(std::ranges::count_if(
            requests, [&](const std::string& r) { return r.find(part) != r.npos; }));
    }
    void send_text(const std::string& text) {
        for (const auto& s : sessions)
            write(s, text);
    }
    // 这条推送连接订阅了这个品种没有。
    static bool carries(const std::string& target, const std::string& name) {
        std::string stream = name + "@depth@100ms";
        std::ranges::transform(stream, stream.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        return unescape(target).find(stream) != target.npos;
    }
    // 断开推送。给了品种就只断订阅了它的那几条。
    void kill_streams(const std::string& name = "") {
        for (const auto& s : sessions)
            if (name.empty() || carries(s->target, name))
                s->ws.next_layer().close();
    }

private:
    asio::awaitable<void> serve(Stream& s) {
        boost::beast::flat_buffer buf;
        for (;;) {
            http::request<http::string_body> m;
            co_await http::async_read(s, buf, m, use_awaitable);
            const std::string target(m.target());
            if (websocket::is_upgrade(m)) {
                if (refuse_stream && refuse_stream(target))
                    co_return;
                auto session = std::make_shared<Session>(std::move(s), target);
                co_await session->ws.async_accept(m, use_awaitable);
                sessions.push_back(session);
                try {
                    boost::beast::flat_buffer b;
                    for (;;)
                        co_await session->ws.async_read(b, use_awaitable);
                } catch (const boost::system::system_error&) {
                    std::erase(sessions, session);
                }
                co_return;
            }
            requests.push_back(target);
            const Reply r = answer(target);
            http::response<http::string_body> resp{static_cast<http::status>(r.status), 11};
            resp.set("X-MBX-USED-WEIGHT-1M", std::to_string(used_weight));
            for (const auto& [k, v] : r.headers)
                resp.set(k, v);
            resp.body() = r.body;
            resp.prepare_payload();
            co_await http::async_write(s, resp, use_awaitable);
        }
    }
    Reply answer(const std::string& target) {
        if (before)
            if (auto r = before(target))
                return *r;
        if (target == "/fapi/v1/exchangeInfo") {
            used_weight += 1;
            json rows = json::array();
            for (const auto& [name, b] : books)
                rows.push_back({{"symbol", name},
                                {"contractType", "PERPETUAL"},
                                {"status", "TRADING"},
                                {"pricePrecision", 2},
                                {"quantityPrecision", 3},
                                {"filters",
                                 {{{"filterType", "PRICE_FILTER"}, {"tickSize", "0.01"}},
                                  {{"filterType", "LOT_SIZE"}, {"stepSize", "0.001"}},
                                  {{"filterType", "MIN_NOTIONAL"}, {"notional", "5"}}}}});
            rows.push_back({{"symbol", "BTCUSDT_270326"},
                            {"contractType", "CURRENT_QUARTER"},
                            {"status", "TRADING"}});
            return {.body = json{{"symbols", rows}}.dump()};
        }
        const std::size_t from = target.find("symbol=") + 7, to = target.find("&limit=");
        const std::string name = unescape(target.substr(from, to - from));
        const auto limit = static_cast<std::size_t>(std::stoul(target.substr(to + 7)));
        used_weight += limit == 1000 ? 20 : 2;
        if (const auto it = stale.find(name); it != stale.end())
            return {.body = it->second};
        return {.body = snapshot(name, limit)};
    }

    static std::string unescape(const std::string& s) {
        std::string out;
        for (std::size_t i = 0; i < s.size(); ++i)
            if (s[i] == '%') {
                out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
                i += 2;
            } else {
                out += s[i];
            }
        return out;
    }

    void write(const std::shared_ptr<Session>& s, std::string text) {
        s->out.push_back(std::move(text));
        if (std::exchange(s->writing, true))
            return;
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

    asio::io_context& io_;
    std::mt19937 rng_{7};
    std::int64_t id_ = 1'000, clock_ms_ = 1'700'000'000'000;
    net::test::Server server_;
};

} // namespace quant::mdbench::test

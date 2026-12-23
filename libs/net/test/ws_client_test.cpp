#include "quant/net/ws_client.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include "fake_server.hpp"

using namespace quant::net;
using namespace quant::net::test;
namespace websocket = boost::beast::websocket;
namespace http = boost::beast::http;
using boost::beast::flat_buffer;
using WsStream = websocket::stream<Stream>;
using Steady = std::chrono::steady_clock;

namespace {

std::int64_t utc_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 默认走 TLS；明文另有一条用例。
class WsTest : public NetTest {
protected:
    struct Event {
        std::uint32_t conn;
        std::string what; // open、close，或者收到的内容
        std::string reason;
    };
    std::vector<Event> events;
    std::unique_ptr<WsClient> client;

    // 服务器一侧完成 TLS 和 WebSocket 握手后，把连接交给 script。
    using WsScript = std::function<asio::awaitable<void>(WsStream& ws, int n)>;
    static Server::Script accept_ws(WsScript script, bool with_tls = true) {
        return [script, with_tls](Stream& s, int n) -> asio::awaitable<void> {
            co_await server_handshake(s, with_tls);
            WsStream ws(std::move(s));
            co_await ws.async_accept(use_awaitable);
            co_await script(ws, n);
        };
    }
    static asio::awaitable<void> send_text(WsStream& ws, std::string text) {
        co_await ws.async_write(asio::buffer(text), use_awaitable);
    }
    static asio::awaitable<std::string> read_text(WsStream& ws) {
        flat_buffer b;
        co_await ws.async_read(b, use_awaitable);
        co_return boost::beast::buffers_to_string(b.data());
    }
    static asio::awaitable<void> read_until_closed(WsStream& ws) {
        for (;;)
            co_await read_text(ws);
    }

    void start(WsConfig cfg) {
        client = std::make_unique<WsClient>(
            io, tls, std::move(cfg),
            WsHandlers{
                .on_open = [this](std::uint32_t c) { events.push_back({c, "open", ""}); },
                .on_frame =
                    [this](std::uint32_t c, std::int64_t, std::string_view f) {
                        events.push_back({c, std::string(f), ""});
                    },
                .on_close = [this](std::uint32_t c,
                                   const std::string& r) { events.push_back({c, "close", r}); }});
    }
    int count(const std::string& what) const {
        int n = 0;
        for (const auto& e : events)
            n += e.what == what;
        return n;
    }
};

} // namespace

// 收发和回复ping
TEST_F(WsTest, SendReceiveAndPong) {
    for (const bool with_tls : {true, false}) {
        bool ponged = false;
        std::string upgrade_target;
        Server server(io, with_tls ? &localhost_cert() : nullptr,
                      [&](Stream& s, int) -> asio::awaitable<void> {
                          co_await server_handshake(s, with_tls);
                          flat_buffer b;
                          http::request<http::string_body> up;
                          co_await http::async_read(s, b, up, use_awaitable);
                          upgrade_target = std::string(up.target());
                          WsStream ws(std::move(s));
                          co_await ws.async_accept(up, use_awaitable);
                          ws.control_callback([&](websocket::frame_type t, std::string_view p) {
                              ponged |= t == websocket::frame_type::pong && p == "hi";
                          });
                          co_await ws.async_ping("hi", use_awaitable);
                          const std::string head = "echo ";
                          for (int i = 0; i < 3; ++i) {
                              // 分两片发，客户端要拼成一条
                              const std::string text = co_await read_text(ws);
                              co_await ws.async_write_some(false, asio::buffer(head),
                                                           use_awaitable);
                              co_await ws.async_write_some(true, asio::buffer(text), use_awaitable);
                          }
                          co_await WsTest::read_until_closed(ws);
                      });
        std::vector<std::string> got;
        std::vector<std::int64_t> stamps;
        std::uint32_t opened = 0;
        const std::int64_t before = utc_ns();
        std::unique_ptr<WsClient> c;
        c = std::make_unique<WsClient>(
            io, tls, WsConfig{.endpoint = server.endpoint(), .target = "/ws?x=1"},
            WsHandlers{.on_open =
                           [&](std::uint32_t id) {
                               opened = id;
                               for (const char* t : {"a", "b", "c"})
                                   EXPECT_TRUE(c->send(id, t));
                               EXPECT_FALSE(c->send(id + 1, "没有这条连接"));
                           },
                       .on_frame =
                           [&](std::uint32_t id, std::int64_t ts, std::string_view f) {
                               EXPECT_EQ(id, opened);
                               stamps.push_back(ts);
                               got.emplace_back(f);
                           },
                       .on_close = [](std::uint32_t, const std::string&) {}});
        ASSERT_TRUE(run_until([&] { return got.size() == 3 && ponged; }));
        EXPECT_EQ(got, (std::vector<std::string>{"echo a", "echo b", "echo c"}));
        EXPECT_EQ(upgrade_target, "/ws?x=1");
        EXPECT_EQ(opened, 1u);
        for (const std::int64_t ts : stamps) {
            EXPECT_GE(ts, before);
            EXPECT_LE(ts, utc_ns());
        }
    }
}

// 断线重连，编号递增
TEST_F(WsTest, ReconnectsWithIncreasingIds) {
    Server server(
        io, &localhost_cert(), accept_ws([](WsStream& ws, int n) -> asio::awaitable<void> {
            co_await send_text(ws, "n" + std::to_string(n));
            if (n == 1)
                co_await ws.async_close({websocket::close_code::going_away, "bye"}, use_awaitable);
            else if (n > 2)
                co_await read_until_closed(ws);
            // n == 2：直接断，不打招呼
        }));
    start({.endpoint = server.endpoint(), .backoff_min = 1ms, .backoff_max = 5ms});
    ASSERT_TRUE(run_until([&] { return count("n3") == 1; }));
    std::vector<std::string> seen;
    for (const auto& e : events)
        seen.push_back(std::to_string(e.conn) + e.what);
    EXPECT_EQ(seen, (std::vector<std::string>{"1open", "1n1", "1close", "2open", "2n2", "2close",
                                              "3open", "3n3"}));
    EXPECT_NE(events[2].reason.find("1001 bye"), std::string::npos) << events[2].reason;
}

// 一连上就被踢，越等越久
TEST_F(WsTest, KickedOnOpenBacksOff) {
    std::vector<Steady::time_point> at;
    Server server(io, &localhost_cert(), accept_ws([&](WsStream&, int) -> asio::awaitable<void> {
                      at.push_back(Steady::now());
                      co_return;
                  }));
    start({.endpoint = server.endpoint(),
           .backoff_min = 20ms,
           .backoff_max = 10s,
           .stable_after = 1h});
    ASSERT_TRUE(run_until([&] { return at.size() == 5; }));
    // 第 n 次至少等 20 × 2^n 的一半。只查下界：机器忙的时候只会更慢
    for (int n = 0; n < 4; ++n)
        EXPECT_GE(at[n + 1] - at[n], 10ms * (1 << n)) << n;
}

// 稳定之后退避复位
TEST_F(WsTest, BackoffResetsOnceStable) {
    int n = 0;
    Server server(io, &localhost_cert(), accept_ws([&](WsStream&, int k) -> asio::awaitable<void> {
                      n = k;
                      co_return;
                  }));
    // stable_after = 0：连上就算稳定，每次都从 20 毫秒开始。
    // 不复位的话连到第 9 次至少要等 10 × (2^8 − 1) = 2550 毫秒。
    start({.endpoint = server.endpoint(),
           .backoff_min = 20ms,
           .backoff_max = 10s,
           .stable_after = 0ms});
    const auto begin = Steady::now();
    ASSERT_TRUE(run_until([&] { return n == 9; }));
    EXPECT_LT(Steady::now() - begin, 2550ms);
}

// 没连上只有关闭回调，服务器回来后能连上
TEST_F(WsTest, FailedConnectOnlyClosesThenRecovers) {
    Endpoint ep;
    {
        Server gone(io, &localhost_cert(),
                    accept_ws([](WsStream&, int) -> asio::awaitable<void> { co_return; }));
        ep = gone.endpoint();
    }
    start({.endpoint = ep, .backoff_min = 1ms, .backoff_max = 10ms});
    ASSERT_TRUE(run_until([&] { return count("close") == 3; }));
    EXPECT_EQ(count("open"), 0);
    EXPECT_FALSE(client->send(events.back().conn, "x"));
    Server back(io, &localhost_cert(), accept_ws([](WsStream& ws, int) -> asio::awaitable<void> {
                    co_await read_until_closed(ws);
                }),
                ep.port);
    ASSERT_TRUE(run_until([&] { return count("open") == 1; }));
    // 每个编号恰好一个 on_close，连着往上数
    std::uint32_t id = 0;
    for (const auto& e : events)
        EXPECT_EQ(e.conn, ++id);
}

// 静默就断，连接卡在握手也断
TEST_F(WsTest, SilenceAndStalledHandshakeDrop) {
    Server server(io, &localhost_cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        if (n == 1) { // 不握手
            asio::steady_timer forever(s.get_executor(), Steady::time_point::max());
            co_await forever.async_wait(use_awaitable);
        }
        co_await server_handshake(s, true);
        WsStream ws(std::move(s));
        co_await ws.async_accept(use_awaitable);
        // 握手之后不读也不写，所以也不会回 pong
        asio::steady_timer forever(ws.get_executor(), Steady::time_point::max());
        co_await forever.async_wait(use_awaitable);
    });
    start({.endpoint = server.endpoint(),
           .connect_timeout = 500ms,
           .silence_timeout = 40ms,
           .backoff_min = 1ms,
           .backoff_max = 1ms});
    ASSERT_TRUE(run_until([&] { return count("close") == 2; }));
    EXPECT_EQ(events[0].reason, "连接超时");
    EXPECT_EQ(events[1].what, "open");
    EXPECT_NE(events[2].reason.find("静默超时"), std::string::npos) << events[2].reason;
}

// 没数据但对方回pong就不断
TEST_F(WsTest, PongKeepsAlive) {
    int pings = 0;
    Server server(io, &localhost_cert(), accept_ws([&](WsStream& ws, int) -> asio::awaitable<void> {
                      ws.control_callback([&](websocket::frame_type t, std::string_view) {
                          pings += t == websocket::frame_type::ping;
                      });
                      co_await read_until_closed(ws); // 读的时候自动回 pong
                  }));
    start({.endpoint = server.endpoint(), .silence_timeout = 600ms});
    ASSERT_TRUE(run_until([&] { return pings == 3; })); // 已经过了一个半静默时长
    EXPECT_EQ(count("close"), 0);
}

// 换连接期间不丢帧
TEST_F(WsTest, RotationLosesNoFrames) {
    // 服务器像行情那样每毫秒推一个序号，每条连接从它连上的那一刻开始收。
    // 单号的连接慢 10 个序号：收到新连接的消息就马上关旧的，会漏掉旧的还在路上的那几个。
    // 第 2 条连接握手时直接断掉：换连接没换成，旧的要接着用。
    std::int64_t seq = 0;
    asio::steady_timer tick(io);
    std::function<void()> pump = [&] {
        tick.expires_after(1ms);
        tick.async_wait([&](error_code ec) {
            if (!ec) {
                ++seq;
                pump();
            }
        });
    };
    pump();
    Server server(io, &localhost_cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, true);
        if (n == 2)
            co_return;
        WsStream ws(std::move(s));
        co_await ws.async_accept(use_awaitable);
        asio::steady_timer t(io);
        for (std::int64_t sent = seq;;) {
            while (sent < seq - (n % 2 ? 10 : 0))
                co_await send_text(ws, std::to_string(++sent));
            t.expires_after(1ms);
            co_await t.async_wait(use_awaitable);
        }
    });
    start({.endpoint = server.endpoint(),
           .backoff_min = 1ms,
           .backoff_max = 1ms,
           .rotate_after = 60ms,
           .rotate_overlap = 200ms});
    ASSERT_TRUE(run_until([&] { return count("open") == 5; }));
    ASSERT_TRUE(run_until([&] { return count("close") == 4; })); // 没换成的 1 条，换下来的 3 条
    tick.cancel();

    std::set<std::int64_t> frames;
    std::map<std::int64_t, int> copies;
    std::set<std::uint32_t> living;
    for (const auto& e : events) {
        if (e.what == "open") {
            living.insert(e.conn);
        } else if (e.what == "close") {
            living.erase(e.conn);
            EXPECT_FALSE(living.empty()) << "关旧的时候新的必须已经开着";
            if (e.conn != 2)
                EXPECT_EQ(e.reason, "换到新连接");
        } else {
            frames.insert(std::stoll(e.what));
            ++copies[std::stoll(e.what)];
        }
    }
    ASSERT_FALSE(frames.empty());
    EXPECT_EQ(static_cast<std::int64_t>(frames.size()), *frames.rbegin() - *frames.begin() + 1)
        << "序号有洞";
    int twice = 0;
    for (const auto& [_, n] : copies)
        twice += n == 2;
    EXPECT_GT(twice, 0) << "两条连接应该有一段同时有数据";
}

// 新连接没数据就不关旧的，旧的断了新的顶上
TEST_F(WsTest, RotationWaitsForDataThenTakesOver) {
    Server server(io, &localhost_cert(),
                  accept_ws([&](WsStream& ws, int n) -> asio::awaitable<void> {
                      if (n == 1) {
                          asio::steady_timer t(io);
                          // 新连接开着之后，旧的再推 30 毫秒，远超过重叠时间，然后断开
                          for (int after = 0; after < 30; after += count("open") == 2) {
                              t.expires_after(1ms);
                              co_await t.async_wait(use_awaitable);
                          }
                          co_await send_text(ws, "last");
                          co_return;
                      }
                      co_await read_until_closed(ws); // 新的只开着，不来数据
                  }));
    start({.endpoint = server.endpoint(),
           .backoff_min = 1h,
           .backoff_max = 1h,
           .rotate_after = 20ms,
           .rotate_overlap = 1ms});
    // 退避是 1 小时：如果旧的断了还要重新连，这里就等不到
    ASSERT_TRUE(run_until([&] { return count("open") == 2 && count("close") == 1; }));
    EXPECT_EQ(count("last"), 1);
    EXPECT_NE(events.back().reason, "换到新连接");
    EXPECT_TRUE(client->send(2, "x"));
}

// 换连接总换不成，也要退避
TEST_F(WsTest, FailedRotationBacksOff) {
    // 旧连接一直好好的，新的每次都建不成。换连接的时刻早就过了，不退避就会一刻不停地连。
    std::vector<Steady::time_point> at;
    Server server(io, &localhost_cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        if (n > 1) {
            at.push_back(Steady::now());
            co_return;
        }
        co_await accept_ws([](WsStream& ws, int) { return read_until_closed(ws); })(s, n);
    });
    start({.endpoint = server.endpoint(),
           .backoff_min = 20ms,
           .backoff_max = 10s,
           .rotate_after = 1ms});
    ASSERT_TRUE(run_until([&] { return at.size() == 5; }));
    for (int n = 0; n < 4; ++n)
        EXPECT_GE(at[n + 1] - at[n], 10ms * (1 << n)) << n;
    EXPECT_TRUE(client->send(1, "x")); // 旧的没受影响
}

// 回调抛异常，连接照常
TEST_F(WsTest, ThrowingCallbackDoesNotBreakConnection) {
    Server server(io, &localhost_cert(), accept_ws([](WsStream& ws, int) -> asio::awaitable<void> {
                      for (const char* t : {"a", "b", "c"})
                          co_await send_text(ws, t);
                      co_await read_text(ws); // 收到一条就断，看客户端会不会重连
                  }));
    std::vector<std::string> seen;
    // 每种回调的第一次都抛
    const auto note = [&](const std::string& what, bool boom) {
        seen.push_back(what);
        if (boom)
            throw std::runtime_error(what);
    };
    WsClient c(io, tls, {.endpoint = server.endpoint(), .backoff_min = 1ms, .backoff_max = 1ms},
               {.on_open = [&](std::uint32_t id) { note("open" + std::to_string(id), id == 1); },
                .on_frame = [&](std::uint32_t id, std::int64_t,
                                std::string_view f) { note(std::string(f), id == 1 && f == "a"); },
                .on_close = [&](std::uint32_t id,
                                const std::string&) { note("close" + std::to_string(id), true); }});
    EXPECT_EQ(run_until_throw(), "open1");
    EXPECT_EQ(run_until_throw(), "a");
    ASSERT_TRUE(run_until([&] { return seen.back() == "c"; }));
    EXPECT_TRUE(c.send(1, "x"));
    EXPECT_EQ(run_until_throw(), "close1");
    ASSERT_TRUE(run_until([&] { return seen.size() == 9; }));
    EXPECT_EQ(seen,
              (std::vector<std::string>{"open1", "a", "b", "c", "close1", "open2", "a", "b", "c"}));
    EXPECT_THROW(c.stop(), std::runtime_error);
    EXPECT_EQ(seen.back(), "close2");
}

// 握手被拒，看得到状态码
TEST_F(WsTest, DeclinedUpgradeShowsStatus) {
    Server server(io, &localhost_cert(), [](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, true);
        flat_buffer b;
        http::request<http::string_body> up;
        co_await http::async_read(s, b, up, use_awaitable);
        const std::string no = "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\n\r\n";
        co_await asio::async_write(s, asio::buffer(no), use_awaitable);
    });
    start({.endpoint = server.endpoint()});
    ASSERT_TRUE(run_until([&] { return count("close") == 1; }));
    EXPECT_NE(events[0].reason.find("HTTP 429"), std::string::npos) << events[0].reason;
}

// 主机名不符拒绝
TEST_F(WsTest, HostnameMismatchRejected) {
    static const Cert other("DNS:other.test");
    tls.add_certificate_authority(asio::buffer(other.cert));
    Server server(io, &other, accept_ws([](WsStream&, int) -> asio::awaitable<void> {
                      ADD_FAILURE() << "不该握手成功";
                      co_return;
                  }));
    start({.endpoint = server.endpoint()});
    ASSERT_TRUE(run_until([&] { return count("close") == 1; }));
    EXPECT_NE(events[0].reason.find("hostname mismatch"), std::string::npos) << events[0].reason;
}

// 单条消息太大就断开
TEST_F(WsTest, OversizedMessageDrops) {
    Server server(io, &localhost_cert(), accept_ws([](WsStream& ws, int) -> asio::awaitable<void> {
                      co_await send_text(ws, std::string(100, 'x'));
                      co_await send_text(ws, std::string(101, 'y'));
                      co_await read_until_closed(ws);
                  }));
    start({.endpoint = server.endpoint(), .max_message = 100});
    ASSERT_TRUE(run_until([&] { return count("close") == 1; }));
    EXPECT_EQ(count(std::string(100, 'x')), 1);
    EXPECT_EQ(count(std::string(101, 'y')), 0);
}

// 停止后每条连接收到一次关闭，不再有动静
TEST_F(WsTest, StopClosesEachOnceThenSilent) {
    Server server(io, &localhost_cert(), accept_ws([](WsStream& ws, int) -> asio::awaitable<void> {
                      co_await send_text(ws, "hi");
                      co_await read_until_closed(ws);
                  }));
    start({.endpoint = server.endpoint(), .rotate_after = 5ms, .rotate_overlap = 1h});
    ASSERT_TRUE(run_until([&] { return count("hi") == 2; })); // 两条都开着
    EXPECT_TRUE(client->send(1, "还没写出去的"));
    client->stop();
    EXPECT_EQ(count("close"), 2);
    EXPECT_EQ(events.back().reason, "已停止");
    EXPECT_FALSE(client->send(1, "x"));
    client->stop();
    const auto size = events.size();
    server.close();
    EXPECT_TRUE(drains());
    EXPECT_EQ(events.size(), size);
}

// 各个时刻析构都安全
TEST_F(WsTest, DestructionIsSafeAnytime) {
    Server server(io, &localhost_cert(), accept_ws([](WsStream& ws, int) -> asio::awaitable<void> {
                      co_await send_text(ws, "hi");
                      co_await read_until_closed(ws);
                  }));
    // 刚建好就析构
    start({.endpoint = server.endpoint()});
    client.reset();
    EXPECT_TRUE(events.empty());
    // 分别在三种回调里析构，之后不能再有回调
    for (const std::string when : {"open", "frame", "close"}) {
        std::unique_ptr<WsClient> c;
        bool dead = false;
        const auto kill = [&] {
            c.reset();
            dead = true;
        };
        const auto alive = [&] { EXPECT_FALSE(dead) << when; };
        c = std::make_unique<WsClient>(
            io, tls, WsConfig{.endpoint = server.endpoint()},
            WsHandlers{.on_open =
                           [&](std::uint32_t) {
                               alive();
                               if (when == "open")
                                   kill();
                           },
                       .on_frame =
                           [&](std::uint32_t, std::int64_t, std::string_view f) {
                               alive();
                               if (when == "frame")
                                   kill();
                               else
                                   c->stop();
                               EXPECT_EQ(f, "hi"); // 客户端没了，这一帧在回调期间也还能读
                           },
                       .on_close =
                           [&](std::uint32_t, const std::string&) {
                               alive();
                               if (when == "close")
                                   kill();
                           }});
        ASSERT_TRUE(run_until([&] { return dead; })) << when;
    }
    server.close();
    EXPECT_TRUE(drains());
}

// 配置不对就抛
TEST_F(WsTest, InvalidConfigThrows) {
    const WsHandlers ok{.on_open = [](std::uint32_t) {},
                        .on_frame = [](std::uint32_t, std::int64_t, std::string_view) {},
                        .on_close = [](std::uint32_t, const std::string&) {}};
    WsHandlers missing = ok;
    missing.on_close = nullptr;
    EXPECT_THROW(WsClient(io, tls, {}, missing), std::invalid_argument);
    EXPECT_THROW(WsClient(io, tls, {.silence_timeout = 0ms}, ok), std::invalid_argument);
    EXPECT_THROW(WsClient(io, tls, {.backoff_min = 2s, .backoff_max = 1s}, ok),
                 std::invalid_argument);
}

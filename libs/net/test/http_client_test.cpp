#include "quant/net/http_client.hpp"

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <openssl/ssl.h>

#include "fake_server.hpp"

using namespace quant::net;
using namespace quant::net::test;
namespace http = boost::beast::http;
using boost::beast::flat_buffer;

namespace {

using Request = http::request<http::string_body>;

asio::awaitable<Request> read_request(Stream& s, flat_buffer& buffer) {
    Request req;
    co_await http::async_read(s, buffer, req, use_awaitable);
    co_return req;
}

asio::awaitable<void> write_text(Stream& s, std::string text) {
    co_await asio::async_write(s, asio::buffer(text), use_awaitable);
}

std::string ok(const std::string& body) {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

// 一直读到对方断开。用来装作「收到了但不吭声」。
asio::awaitable<void> read_until_closed(Stream& s) {
    std::array<char, 256> trash;
    for (;;)
        co_await s.async_read_some(asio::buffer(trash), use_awaitable);
}

// 明文和 TLS 各跑一遍。
class HttpTest : public NetTest, public testing::WithParamInterface<bool> {
protected:
    const Cert* cert() const { return GetParam() ? &localhost_cert() : nullptr; }

    // 发一个请求，等到回调。
    HttpResponse get(HttpClient& c, HttpRequest req = {.target = "/"}) {
        std::optional<HttpResponse> got;
        c.request(std::move(req), [&](HttpResponse r) { got = std::move(r); });
        EXPECT_TRUE(run_until([&] { return got.has_value(); }));
        return got.value_or(HttpResponse{});
    }
};

INSTANTIATE_TEST_SUITE_P(Net, HttpTest, testing::Bool(),
                         [](const auto& info) { return info.param ? "Tls" : "Plain"; });

} // namespace

TEST_P(HttpTest, 长连接复用且按顺序) {
    std::vector<std::string> seen;
    std::string sni;
    Server server(io, cert(), [&](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        if (GetParam())
            if (const char* name =
                    SSL_get_servername(s.tls().native_handle(), TLSEXT_NAMETYPE_host_name))
                sni = name;
        flat_buffer buffer;
        for (;;) {
            Request r = co_await read_request(s, buffer);
            seen.push_back(std::string(r.method_string()) + " " + std::string(r.target()) + " " +
                           std::string(r["X-Key"]) + " " + std::string(r["Content-Length"]) + " " +
                           r.body());
            EXPECT_EQ(r["Host"], "localhost:" + std::to_string(server.endpoint().port));
            co_await write_text(s, "HTTP/1.1 201 Created\r\nX-Used-Weight: 42\r\nContent-Length: " +
                                       std::to_string(r.target().size()) + "\r\n\r\n" +
                                       std::string(r.target()));
        }
    });
    HttpClient c(io, tls, server.endpoint());
    std::vector<HttpResponse> got;
    const auto save = [&](HttpResponse r) { got.push_back(std::move(r)); };
    c.request({.target = "/a?x=1"}, save);
    c.request({.method = "POST", .target = "/b", .headers = {{"X-Key", "k"}}, .body = "hello"},
              save);
    c.request({.method = "PUT", .target = "/c", .body = "{}"}, save);
    c.request({.method = "DELETE", .target = "/d"}, save);
    ASSERT_TRUE(run_until([&] { return got.size() == 4; }));

    EXPECT_EQ(server.accepted(), 1);
    EXPECT_EQ(seen, (std::vector<std::string>{"GET /a?x=1   ", "POST /b k 5 hello", "PUT /c  2 {}",
                                              "DELETE /d   "}));
    const std::array<std::string, 4> bodies{"/a?x=1", "/b", "/c", "/d"};
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(got[i].outcome, Outcome::Ok) << got[i].error;
        EXPECT_EQ(got[i].status, 201);
        EXPECT_EQ(got[i].body, bodies[i]);
        EXPECT_EQ(got[i].header("x-used-weight"), "42");
        EXPECT_EQ(got[i].header("no-such"), "");
    }
    if (GetParam())
        EXPECT_EQ(sni, "localhost");
}

TEST_P(HttpTest, 超时分得清发没发出去) {
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        co_await write_text(s, ok("n" + std::to_string(n)));
        co_await read_until_closed(s); // 每条连接只回第一个请求，后面的收下不回
    });
    HttpClient c(io, tls, server.endpoint());
    EXPECT_EQ(get(c).body, "n1"); // 先把连接建好，下面的超时只和等响应有关
    std::optional<HttpResponse> written, queued, later;
    std::vector<int> order;
    c.request({.target = "/slow", .timeout = 150ms}, [&](HttpResponse r) {
        written = std::move(r);
        order.push_back(1);
    });
    c.request({.target = "/queued", .timeout = 50ms}, [&](HttpResponse r) {
        queued = std::move(r);
        order.push_back(2);
    });
    c.request({.target = "/later"}, [&](HttpResponse r) { later = std::move(r); });
    ASSERT_TRUE(run_until([&] { return later.has_value(); }));

    EXPECT_EQ(order, (std::vector<int>{2, 1})); // 排队的到点就报，不等前面那个
    EXPECT_EQ(queued->outcome, Outcome::NotSent);
    EXPECT_EQ(written->outcome, Outcome::Unknown) << written->error;
    EXPECT_EQ(written->status, 0);
    EXPECT_EQ(later->outcome, Outcome::Ok) << later->error;
    EXPECT_EQ(later->body, "n2");
    EXPECT_EQ(server.accepted(), 2); // 超时后旧连接不能再用，晚到的响应会被当成下一个的
}

TEST_P(HttpTest, 响应写到一半断开) {
    Server server(io, cert(), [&](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        co_await write_text(s, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nhalf");
    });
    HttpClient c(io, tls, server.endpoint());
    const HttpResponse r = get(c);
    EXPECT_EQ(r.outcome, Outcome::Unknown);
    EXPECT_EQ(r.status, 200); // 收到过响应头，说明请求到了
    EXPECT_EQ(r.body, "");
}

TEST_P(HttpTest, 请求写出后断开报不确定且不重发) {
    int requests = 0;
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        const Request r = co_await read_request(s, buffer);
        ++requests;
        if (n == 1)
            co_return; // 收下了，不回就断
        EXPECT_EQ(r.target(), "/second");
        co_await write_text(s, ok("done"));
    });
    HttpClient c(io, tls, server.endpoint());
    std::optional<HttpResponse> first, second;
    c.request({.method = "POST", .target = "/first"},
              [&](HttpResponse r) { first = std::move(r); });
    // 已经在排队、还没写出去的，换条连接照发
    c.request({.method = "POST", .target = "/second"},
              [&](HttpResponse r) { second = std::move(r); });
    ASSERT_TRUE(run_until([&] { return first && second; }));
    EXPECT_EQ(first->outcome, Outcome::Unknown);
    EXPECT_EQ(first->status, 0);
    EXPECT_EQ(second->outcome, Outcome::Ok) << second->error;
    EXPECT_EQ(requests, 2);
}

TEST_P(HttpTest, 闲着时断开_下个请求自动重连) {
    bool client_closed = false;
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        co_await write_text(s, ok(std::to_string(n)));
        // 只关自己这一半，这样能看到客户端什么时候发现了、也跟着关
        s.next_layer().shutdown(tcp::socket::shutdown_send);
        std::array<char, 64> trash;
        error_code ec;
        co_await s.next_layer().async_read_some(asio::buffer(trash),
                                                asio::redirect_error(use_awaitable, ec));
        client_closed = true;
    });
    HttpClient c(io, tls, server.endpoint());
    EXPECT_EQ(get(c).body, "1");
    ASSERT_TRUE(run_until([&] { return client_closed; }));
    const HttpResponse r = get(c);
    EXPECT_EQ(r.outcome, Outcome::Ok) << r.error;
    EXPECT_EQ(r.body, "2");
}

TEST_P(HttpTest, 闲置太久主动断开) {
    bool client_closed = false;
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        co_await write_text(s, ok(std::to_string(n)));
        try {
            co_await read_until_closed(s);
        } catch (const boost::system::system_error&) {
            client_closed = true;
        }
    });
    HttpClient c(io, tls, server.endpoint(), {.max_idle = 30ms});
    EXPECT_EQ(get(c).body, "1");
    ASSERT_TRUE(run_until([&] { return client_closed; }));
    EXPECT_EQ(get(c).body, "2");
}

TEST_P(HttpTest, 超大正文拒绝) {
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        if (n == 1) // 先声明长度
            co_await write_text(s, ok(std::string(101, 'x')));
        else if (n == 2) // 不声明，一块一块来
            co_await write_text(s, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n40\r\n" +
                                       std::string(64, 'x') + "\r\n40\r\n" + std::string(64, 'x') +
                                       "\r\n0\r\n\r\n");
        else
            co_await write_text(s, ok(std::string(100, 'x')));
        co_await read_until_closed(s);
    });
    HttpClient c(io, tls, server.endpoint(), {.max_body = 100});
    for (int i = 0; i < 2; ++i) {
        const HttpResponse r = get(c);
        EXPECT_EQ(r.outcome, Outcome::Unknown);
        EXPECT_EQ(r.status, 200);
        EXPECT_EQ(r.body, "");
    }
    const HttpResponse r = get(c); // 刚好等于上限可以
    EXPECT_EQ(r.outcome, Outcome::Ok) << r.error;
    EXPECT_EQ(r.body.size(), 100u);
}

TEST_P(HttpTest, 响应后面跟着多余字节_连接不再用) {
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        // 先来一个 1xx 中间通知，再是正式响应，后面还粘着一个没人要的响应
        co_await write_text(s, "HTTP/1.1 103 Early Hints\r\n\r\n" + ok(std::to_string(n)) +
                                   ok("stale"));
        co_await read_until_closed(s);
    });
    HttpClient c(io, tls, server.endpoint());
    std::vector<std::string> bodies;
    for (int i = 0; i < 3; ++i)
        c.request({.target = "/"}, [&](HttpResponse r) { bodies.push_back(r.body); });
    ASSERT_TRUE(run_until([&] { return bodies.size() == 3; }));
    EXPECT_EQ(bodies, (std::vector<std::string>{"1", "2", "3"}));
}

TEST_P(HttpTest, 停止时全部回调_之后不再有动静) {
    bool received = false;
    Server server(io, cert(), [&](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        received = true;
        co_await read_until_closed(s);
    });
    HttpClient c(io, tls, server.endpoint());
    std::vector<HttpResponse> got;
    const auto save = [&](HttpResponse r) { got.push_back(std::move(r)); };
    c.request({.target = "/1"}, save);
    c.request({.target = "/2"}, save);
    ASSERT_TRUE(run_until([&] { return received; }));
    c.stop();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].outcome, Outcome::Unknown);
    EXPECT_EQ(got[1].outcome, Outcome::NotSent);
    c.stop();
    c.request({.target = "/3"}, save);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[2].outcome, Outcome::NotSent);
    for (const auto& r : got)
        EXPECT_TRUE(r.stopped);
    server.close();
    EXPECT_TRUE(drains());
    EXPECT_EQ(got.size(), 3u);
}

TEST_P(HttpTest, 各个时刻析构都安全) {
    bool received = false;
    Server server(io, cert(), [&](Stream& s, int n) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        co_await read_request(s, buffer);
        received = true;
        if (n == 1)
            co_await read_until_closed(s);
        co_await write_text(s, ok("x"));
    });
    const auto never = [](HttpResponse) { ADD_FAILURE() << "析构之后不该回调"; };

    // 刚发、还没开始连
    std::make_unique<HttpClient>(io, tls, server.endpoint())->request({.target = "/"}, never);
    // 在等响应
    auto c = std::make_unique<HttpClient>(io, tls, server.endpoint());
    c->request({.target = "/"}, never);
    c->request({.target = "/"}, never);
    ASSERT_TRUE(run_until([&] { return received; }));
    c.reset();
    // 在自己的回调里
    c = std::make_unique<HttpClient>(io, tls, server.endpoint());
    c->request({.target = "/"}, [&](HttpResponse) { c.reset(); });
    c->request({.target = "/"}, never);
    ASSERT_TRUE(run_until([&] { return !c; }));
    // 在 stop 触发的回调里
    c = std::make_unique<HttpClient>(io, tls, server.endpoint());
    c->request({.target = "/"}, [&](HttpResponse) { c.reset(); });
    c->request({.target = "/"}, never);
    c->stop();
    EXPECT_FALSE(c);

    server.close();
    EXPECT_TRUE(drains());
}

TEST_P(HttpTest, 事件循环先没了也不泄漏) {
    // 不收尾就把 io_context 析构掉：挂着的协程要能跟着释放（asan 查泄漏）。
    asio::io_context other;
    Server server(other, cert(), [&](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        co_await read_until_closed(s);
    });
    HttpClient c(other, tls, server.endpoint());
    c.request({.target = "/"}, [](HttpResponse) {});
    other.run_for(20ms);
}

TEST_P(HttpTest, 在回调里接着发) {
    Server server(io, cert(), [&](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, GetParam());
        flat_buffer buffer;
        for (;;) {
            co_await read_request(s, buffer);
            co_await write_text(s, ok("x"));
        }
    });
    HttpClient c(io, tls, server.endpoint());
    int left = 50;
    std::function<void(HttpResponse)> next = [&](HttpResponse r) {
        EXPECT_EQ(r.outcome, Outcome::Ok) << r.error;
        if (--left > 0)
            c.request({.target = "/"}, next);
    };
    c.request({.target = "/"}, next);
    ASSERT_TRUE(run_until([&] { return left == 0; }));
    EXPECT_EQ(server.accepted(), 1);
}

using HttpOnce = NetTest;

TEST_F(HttpOnce, 连不上_肯定没发出去) {
    Endpoint nobody;
    {
        Server gone(io, nullptr, [](Stream&, int) -> asio::awaitable<void> { co_return; });
        nobody = gone.endpoint(); // 端口随即关掉，没人在听
    }
    HttpClient c(io, tls, nobody);
    std::vector<HttpResponse> got;
    for (int i = 0; i < 2; ++i)
        c.request({.target = "/"}, [&](HttpResponse r) { got.push_back(std::move(r)); });
    ASSERT_TRUE(run_until([&] { return got.size() == 2; }));
    for (const auto& r : got) {
        EXPECT_EQ(r.outcome, Outcome::NotSent);
        EXPECT_NE(r.error.find("连接失败"), std::string::npos) << r.error;
    }
}

TEST_F(HttpOnce, 证书不对就拒绝_一个字节都不发) {
    static const Cert stranger("DNS:localhost"), other_host("DNS:other.test");
    // 不在信任列表里的证书；受信任但不是发给这个主机名的证书
    tls.add_certificate_authority(asio::buffer(other_host.cert));
    // 调用方把上下文设成不校验也没用
    tls.set_verify_mode(asio::ssl::verify_none);
    for (const auto& [cert, why] : {std::pair(&stranger, "self-signed certificate"),
                                    std::pair(&other_host, "hostname mismatch")}) {
        bool handshake_ok = false;
        Server server(io, cert, [&](Stream& s, int) -> asio::awaitable<void> {
            co_await server_handshake(s, true);
            // TLS 1.3 里服务器先完成握手，客户端验完证书才断开；所以看它有没有发来应用数据
            std::array<char, 16> b;
            co_await s.async_read_some(asio::buffer(b), use_awaitable);
            handshake_ok = true;
        });
        HttpClient c(io, tls, server.endpoint());
        std::optional<HttpResponse> got;
        c.request({.target = "/"}, [&](HttpResponse r) { got = std::move(r); });
        ASSERT_TRUE(run_until([&] { return got.has_value(); }));
        EXPECT_EQ(got->outcome, Outcome::NotSent);
        EXPECT_NE(got->error.find(why), std::string::npos) << got->error;
        server.close();
        c.stop();
        EXPECT_TRUE(drains());
        EXPECT_FALSE(handshake_ok);
    }
}

TEST_F(HttpOnce, 按IP连时核对证书里的IP) {
    static const Cert ip_cert("IP:127.0.0.1");
    tls.add_certificate_authority(asio::buffer(ip_cert.cert));
    for (const Cert* cert : {&ip_cert, &localhost_cert()}) {
        Server server(io, cert, [&](Stream& s, int) -> asio::awaitable<void> {
            co_await server_handshake(s, true);
            EXPECT_EQ(SSL_get_servername(s.tls().native_handle(), TLSEXT_NAMETYPE_host_name),
                      nullptr);
            flat_buffer buffer;
            co_await read_request(s, buffer);
            co_await write_text(s, ok("x"));
        });
        Endpoint ep = server.endpoint();
        ep.host = "127.0.0.1";
        HttpClient c(io, tls, ep);
        std::optional<HttpResponse> got;
        c.request({.target = "/"}, [&](HttpResponse r) { got = std::move(r); });
        ASSERT_TRUE(run_until([&] { return got.has_value(); }));
        EXPECT_EQ(got->outcome, cert == &ip_cert ? Outcome::Ok : Outcome::NotSent) << got->error;
    }
}

TEST_F(HttpOnce, 握手卡住时按时超时) {
    Server server(io, &localhost_cert(), [](Stream& s, int) -> asio::awaitable<void> {
        std::array<char, 256> trash; // 收下客户端的握手消息，不回
        for (;;)
            co_await s.next_layer().async_read_some(asio::buffer(trash), use_awaitable);
    });
    HttpClient c(io, tls, server.endpoint());
    std::optional<HttpResponse> got;
    c.request({.target = "/", .timeout = 50ms}, [&](HttpResponse r) { got = std::move(r); });
    ASSERT_TRUE(run_until([&] { return got.has_value(); }));
    EXPECT_EQ(got->outcome, Outcome::NotSent);
}

TEST_F(HttpOnce, 非法请求当场抛) {
    HttpClient c(io, tls, {.host = "localhost"});
    const auto cb = [](HttpResponse) {};
    EXPECT_THROW(c.request({.method = "HEAD", .target = "/"}, cb), std::invalid_argument);
    EXPECT_THROW(c.request({.target = "/a HTTP/1.1\r\nX: y"}, cb), std::invalid_argument);
    EXPECT_THROW(c.request({.target = ""}, cb), std::invalid_argument);
    EXPECT_THROW(c.request({.target = "/", .headers = {{"X", "a\r\nY: b"}}}, cb),
                 std::invalid_argument);
    EXPECT_THROW(c.request({.target = "/", .headers = {{"X: a\r\nY", "b"}}}, cb),
                 std::invalid_argument);
    EXPECT_THROW(c.request({.target = "/"}, nullptr), std::invalid_argument);
}

TEST_F(HttpOnce, 从别的线程用post投进来) {
    // 网关的真实用法：io_context 在自己的线程上跑，别的线程只 post。给 tsan 查。
    Server server(io, &localhost_cert(), [](Stream& s, int) -> asio::awaitable<void> {
        co_await server_handshake(s, true);
        flat_buffer buffer;
        for (;;) {
            co_await read_request(s, buffer);
            co_await write_text(s, ok("x"));
        }
    });
    HttpClient c(io, tls, server.endpoint());
    int good = 0;
    std::thread worker([&] { io.run_for(10s); });
    for (int i = 0; i < 100; ++i)
        asio::post(io, [&] {
            c.request({.target = "/"}, [&](HttpResponse r) {
                good += r.outcome == Outcome::Ok;
                if (good == 100) {
                    c.stop();
                    server.close();
                }
            });
        });
    worker.join();
    EXPECT_EQ(good, 100);
}

#include "local_http.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <string_view>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

namespace quant::app {

using nlohmann::json;
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

namespace {

constexpr std::size_t kMaxSessions = 32;

bool local_host(std::string_view host) {
    if (auto colon = host.rfind(':'); colon != std::string_view::npos && host.back() != ']') {
        const auto port = host.substr(colon + 1);
        if (port.empty() || !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; }))
            return false;
        host = host.substr(0, colon);
    }
    return host == "127.0.0.1" || host == "localhost";
}

} // namespace

struct LocalHttp::Impl {
    asio::io_context& io;
    Handlers handlers;
    tcp::acceptor acceptor;
    std::size_t sessions = 0;

    Impl(asio::io_context& context, std::uint16_t port, Handlers h)
        : io(context), handlers(std::move(h)),
          acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), port)) {}

    http::response<http::string_body> answer(const http::request<http::string_body>& req) {
        auto reply = [&](unsigned status, const char* type, std::string body) {
            http::response<http::string_body> r{static_cast<http::status>(status), req.version()};
            r.set(http::field::content_type, type);
            r.set(http::field::x_content_type_options, "nosniff");
            r.keep_alive(req.keep_alive());
            r.body() = std::move(body);
            r.prepare_payload();
            return r;
        };
        auto refuse = [&](unsigned status, const std::string& why) {
            return reply(status, "application/json", json{{"error", why}}.dump() + "\n");
        };
        if (!local_host(req[http::field::host]))
            return refuse(403, "Host 必须是 127.0.0.1 或 localhost");
        const auto target = req.target();
        if (target == "/cmd" && handlers.command) {
            if (req.method() != http::verb::post)
                return refuse(405, "只接受 POST");
            if (req.find(http::field::origin) != req.end())
                return refuse(403, "不接受网页发来的请求");
            if (req[http::field::content_type] != "application/json")
                return refuse(415, "Content-Type 必须是 application/json");
            auto [status, body] = handlers.command(req.body());
            return reply(status, "application/json", std::move(body));
        }
        const auto* page = target == "/metrics" ? &handlers.metrics
                           : target == "/state" ? &handlers.state
                                                : nullptr;
        if (!page || !*page)
            return refuse(404, "没有这个地址");
        if (req.method() != http::verb::get)
            return refuse(405, "只接受 GET");
        return reply(200, target == "/metrics" ? "text/plain; version=0.0.4" : "application/json",
                     (*page)());
    }

    asio::awaitable<void> session(tcp::socket socket) {
        beast::tcp_stream stream(std::move(socket));
        try {
            beast::flat_buffer buffer;
            for (;;) {
                stream.expires_after(std::chrono::seconds(10)); // 连着不说话的，断掉
                http::request_parser<http::string_body> parser;
                parser.body_limit(4096);
                co_await http::async_read(stream, buffer, parser, asio::use_awaitable);
                auto response = answer(parser.get());
                co_await http::async_write(stream, response, asio::use_awaitable);
                if (!response.keep_alive())
                    break;
            }
        } catch (const std::exception&) {
            // 对方断开、超时、发来的不是 HTTP：都只影响这一条连接
        }
        beast::error_code ignored;
        stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
        --sessions;
    }

    asio::awaitable<void> listen() {
        for (;;) {
            beast::error_code ec;
            tcp::socket socket =
                co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, ec));
            if (ec == asio::error::operation_aborted)
                co_return;
            if (ec) { // 多半是文件描述符用完了，等一会儿再接，别空转
                asio::steady_timer pause(io, std::chrono::milliseconds(100));
                co_await pause.async_wait(asio::use_awaitable);
                continue;
            }
            if (sessions >= kMaxSessions)
                continue; // 直接关掉
            ++sessions;
            asio::co_spawn(io, session(std::move(socket)), asio::detached);
        }
    }
};

LocalHttp::LocalHttp(asio::io_context& io, std::uint16_t port, Handlers handlers)
    : impl_(std::make_unique<Impl>(io, port, std::move(handlers))) {}
LocalHttp::~LocalHttp() = default;

void LocalHttp::start() {
    asio::co_spawn(impl_->io, impl_->listen(), asio::detached);
}
std::uint16_t LocalHttp::port() const {
    return impl_->acceptor.local_endpoint().port();
}

} // namespace quant::app

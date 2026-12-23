#pragma once

// 内部头：一条 TCP 连接，可以带 TLS，也可以不带。
// 带不带是运行时决定的，这样 HTTP 和 WebSocket 客户端各自只有一份代码，不用按类型写成模板。

#include <cstddef>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/async_result.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/prepend.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core/role.hpp>
#include <boost/system/error_code.hpp>

#include "quant/net/endpoint.hpp"

namespace quant::net {

namespace asio = boost::asio;
using asio::ip::tcp;
using boost::system::error_code;

class Stream {
public:
    using executor_type = tcp::socket::executor_type;

    Stream(asio::io_context& io, asio::ssl::context& ctx, bool tls) : s_(io, ctx), tls_(tls) {}

    executor_type get_executor() { return s_.get_executor(); }
    // Beast 靠这个名字找到最底下的 socket，静默超时时直接关掉它。
    tcp::socket& next_layer() { return s_.next_layer(); }
    asio::ssl::stream<tcp::socket>& tls() { return s_; }

    // 关掉之后不会再打开：关的时候可能正在解析域名，那时还没有 socket 可关，所以要记一笔。
    void close() {
        closed_ = true;
        error_code ignored; // 反正不用这条连接了，关的时候出什么错都一样
        s_.next_layer().close(ignored);
    }
    bool closed() const { return closed_; }

    template <class Buffers, class Token> auto async_read_some(const Buffers& b, Token&& token) {
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            [this](auto handler, const Buffers& buffers) {
                if (tls_)
                    s_.async_read_some(buffers, std::move(handler));
                else
                    s_.next_layer().async_read_some(buffers, std::move(handler));
            },
            token, b);
    }
    template <class Buffers, class Token> auto async_write_some(const Buffers& b, Token&& token) {
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            [this](auto handler, const Buffers& buffers) {
                if (tls_)
                    s_.async_write_some(buffers, std::move(handler));
                else
                    s_.next_layer().async_write_some(buffers, std::move(handler));
            },
            token, b);
    }

private:
    asio::ssl::stream<tcp::socket> s_;
    bool tls_;
    bool closed_ = false;
};

// WebSocket 收到对方的关闭帧、回完之后，Beast 用它断开连接。
// 直接关，不等对方先断：等的话，对方不动我们就得干等，重连会被拖后。
template <class Handler>
void async_teardown(boost::beast::role_type, Stream& s, Handler&& handler) {
    s.close();
    asio::post(s.get_executor(), asio::prepend(std::forward<Handler>(handler), error_code{}));
}

// 挨个试这些地址，直到连上一个，返回最后一次的结果。中途被 close 就不再往下试。
asio::awaitable<error_code> connect(Stream& s, std::vector<tcp::endpoint> addrs);

// 解析域名、连接、TLS 握手（校验证书链和主机名）。成功返回空串，失败返回原因。
// 中途被 close 会失败返回；但系统的域名解析打断不了，要等它自己返回。
asio::awaitable<std::string> open(Stream& s, const Endpoint& ep);

// 事件循环里触发的回调都从这里过（stop 里的除外，那里直接抛给调 stop
// 的人）。它抛的异常挪到事件循环里再抛，照样从 io_context::run 出来，
// 但不打断我们自己的协程：打断了，连接还算开着却没人读，后面的数据和请求就无声地丢了。
template <class F> void call_user(asio::io_context& io, F&& f) {
    try {
        std::forward<F>(f)();
    } catch (...) {
        asio::post(io, [e = std::current_exception()] { std::rethrow_exception(e); });
    }
}

// HTTP 的 Host 头：不是默认端口就要带上端口。
std::string host_header(const Endpoint& ep);

} // namespace quant::net

#include "quant/net/http_client.hpp"

#include <algorithm>
#include <deque>
#include <exception>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/string.hpp>
#include <boost/beast/http.hpp>

#include "stream.hpp"

namespace quant::net {

namespace beast = boost::beast;
namespace http = beast::http;

namespace {

// 编成一整块字节，一次写出去。
std::string serialize(HttpRequest&& r, const std::string& host) {
    const http::verb verb = http::string_to_verb(r.method);
    if (verb != http::verb::get && verb != http::verb::post && verb != http::verb::put &&
        verb != http::verb::delete_)
        throw std::invalid_argument("不支持的 HTTP 方法：" + r.method);
    // 换行能让一个请求变成两个，空格能改掉请求行的结构。报错里不带内容，里面可能有签名。
    if (r.target.empty() || r.target[0] != '/' ||
        std::any_of(r.target.begin(), r.target.end(), [](char c) { return c <= ' ' || c > '~'; }))
        throw std::invalid_argument("请求路径要以 / 开头，且不能有空白和非 ASCII 字符");

    http::request<http::string_body> m{verb, r.target, 11};
    m.set(http::field::host, host);
    m.set(http::field::user_agent, "quant");
    for (const auto& [name, value] : r.headers) {
        if (name.empty() ||
            std::any_of(name.begin(), name.end(),
                        [](char c) { return c <= ' ' || c > '~' || c == ':'; }) ||
            value.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos)
            throw std::invalid_argument("请求头里有非法字符");
        m.set(name, value);
    }
    m.body() = std::move(r.body);
    m.prepare_payload();
    std::ostringstream out;
    out << m;
    return std::move(out).str();
}

} // namespace

std::string_view HttpResponse::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (beast::iequals(k, name))
            return v;
    return {};
}

struct HttpClient::Impl : std::enable_shared_from_this<Impl> {
    struct Pending {
        std::string wire;
        Callback callback; // 空了表示已经回调过
        asio::steady_timer timer;
        bool written = false; // 开始写了。之后再出错都算「不确定」
    };
    struct Conn {
        Stream stream;
        bool writing = false; // 请求还没写完
    };

    asio::io_context& io;
    asio::ssl::context& tls;
    Endpoint endpoint;
    HttpConfig config;

    std::deque<std::shared_ptr<Pending>> queue;
    std::shared_ptr<Pending> active; // 正在连接、正在写或者在等响应的那一个
    // 当前的连接。换掉或关掉它就把这里改掉，旧协程醒来发现不是自己了就直接退出。
    // 还没连上的时候一定有 active：没有请求就不去连。
    std::shared_ptr<Conn> conn;
    asio::steady_timer idle_timer;
    bool stopped = false;
    bool silent = false; // 析构了，不许再回调

    Impl(asio::io_context& i, asio::ssl::context& t, Endpoint e, HttpConfig c)
        : io(i), tls(t), endpoint(std::move(e)), config(c), idle_timer(i) {}

    void request(HttpRequest req, Callback callback) {
        if (!callback)
            throw std::invalid_argument("没给回调");
        const auto timeout = req.timeout;
        auto p = std::make_shared<Pending>(
            Pending{.wire = serialize(std::move(req), host_header(endpoint)),
                    .callback = std::move(callback),
                    .timer = asio::steady_timer(io)});
        if (stopped) {
            finish(p, {.stopped = true, .error = "已停止"});
            return;
        }
        p->timer.expires_after(timeout);
        p->timer.async_wait([self = shared_from_this(), p](error_code ec) {
            if (!ec && p->callback)
                self->on_timeout(p);
        });
        queue.push_back(std::move(p));
        pump();
    }

    // 空着就取下一个请求去发；没有请求就开始算闲置时间。
    void pump() {
        if (stopped || active)
            return;
        if (queue.empty()) {
            if (conn)
                arm_idle();
            return;
        }
        active = std::move(queue.front());
        queue.pop_front();
        if (conn) {
            send();
            return;
        }
        conn = std::make_shared<Conn>(Conn{Stream(io, tls, endpoint.tls)});
        asio::co_spawn(io, run(shared_from_this(), conn), [](std::exception_ptr e) {
            if (e)
                std::rethrow_exception(e);
        });
    }

    void arm_idle() {
        idle_timer.expires_after(config.max_idle);
        idle_timer.async_wait([self = shared_from_this()](error_code ec) {
            if (!ec && !self->active && self->conn)
                self->lost(self->conn, "闲置太久");
        });
    }

    void send() {
        active->written = true;
        conn->writing = true;
        // 处理函数里留着 active 的引用：写的过程中请求超时了，这块内存也不能先释放。
        asio::async_write(
            conn->stream, asio::buffer(active->wire),
            [self = shared_from_this(), c = conn, p = active](error_code ec, std::size_t) {
                c->writing = false;
                if (ec)
                    self->lost(c, "写请求失败：" + ec.message());
            });
    }

    // 一条连接从建立到断开。连上之后一直挂着一个读：有请求时它读到的是响应；
    // 没请求时它能马上发现对方关了连接，下个请求就不会写到一条死连接上。
    static asio::awaitable<void> run(std::shared_ptr<Impl> self, std::shared_ptr<Conn> c) {
        const std::string failed = co_await open(c->stream, self->endpoint);
        if (self->conn != c)
            co_return;
        if (!failed.empty()) {
            self->lost(c, failed);
            co_return;
        }
        self->send();

        beast::flat_buffer buffer;
        for (;;) {
            http::response_parser<http::string_body> parser;
            parser.body_limit(self->config.max_body);
            error_code ec;
            co_await http::async_read(c->stream, buffer, parser,
                                      asio::redirect_error(asio::use_awaitable, ec));
            if (self->conn != c)
                co_return;
            if (ec) {
                self->lost(c, "读响应失败：" + ec.message(),
                           parser.is_header_done() ? parser.get().result_int() : 0);
                co_return;
            }
            if (parser.get().result_int() < 200) // 1xx 只是中间通知，正式的响应在后面
                continue;
            if (!self->active) { // 没人问就来了响应，例如服务器断开前发的 408
                self->lost(c, "收到多余的响应");
                co_return;
            }

            const bool keep = parser.keep_alive();
            auto m = parser.release();
            HttpResponse r{.outcome = Outcome::Ok, .status = static_cast<int>(m.result_int())};
            for (const auto& f : m)
                r.headers.emplace_back(f.name_string(), f.value());
            r.body = std::move(m.body());
            // 请求没写完就来了响应，或者响应后面还跟着别的字节：再用这条连接，
            // 下一个请求可能会认错响应，所以不要了。
            if (!keep || c->writing || buffer.size() != 0) {
                self->conn.reset();
                c->stream.close();
            }
            self->report(std::exchange(self->active, nullptr), std::move(r));
            self->pump();
            if (self->conn != c)
                co_return;
        }
    }

    // 连接没了。正在处理的请求按写没写出去报错，还在排队的接着用新连接发。
    void lost(const std::shared_ptr<Conn>& c, const std::string& reason, int status = 0) {
        if (conn != c)
            return;
        conn->stream.close();
        conn.reset();
        if (active) {
            auto p = std::exchange(active, nullptr);
            report(p, {.outcome = p->written ? Outcome::Unknown : Outcome::NotSent,
                       .status = status,
                       .error = reason});
        }
        pump();
    }

    void on_timeout(const std::shared_ptr<Pending>& p) {
        if (p == active) {
            // 连接一起丢掉，否则晚到的响应会被当成下一个请求的
            lost(conn, p->written ? "超时：没等到响应" : "超时：没连上");
            return;
        }
        std::erase(queue, p);
        report(p, {.error = "超时：还在排队"});
    }

    void report(const std::shared_ptr<Pending>& p, HttpResponse r) {
        call_user(io, [&] { finish(p, std::move(r)); });
    }

    void finish(const std::shared_ptr<Pending>& p, HttpResponse r) {
        Callback cb = std::exchange(p->callback, nullptr);
        p->timer.cancel();
        if (cb && !silent)
            cb(std::move(r));
    }

    void stop() {
        if (stopped)
            return;
        stopped = true;
        idle_timer.cancel();
        if (conn) {
            conn->stream.close();
            conn.reset();
        }
        auto rest = std::move(queue);
        queue.clear();
        if (active)
            rest.push_front(std::exchange(active, nullptr));
        std::exception_ptr first;
        for (const auto& p : rest) {
            try {
                finish(p, {.outcome = p->written ? Outcome::Unknown : Outcome::NotSent,
                           .stopped = true,
                           .error = "已停止"});
            } catch (...) { // 先把剩下的都回调完再抛
                first = first ? first : std::current_exception();
            }
        }
        if (first)
            std::rethrow_exception(first);
    }
};

HttpClient::HttpClient(asio::io_context& io, asio::ssl::context& tls, Endpoint endpoint,
                       HttpConfig config)
    : impl_(std::make_shared<Impl>(io, tls, std::move(endpoint), config)) {}

HttpClient::~HttpClient() {
    impl_->silent = true;
    impl_->stop();
}

void HttpClient::request(HttpRequest req, Callback callback) {
    // 留一份引用：回调里可能把客户端析构了。stop 也一样。
    const auto keep = impl_;
    keep->request(std::move(req), std::move(callback));
}

void HttpClient::stop() {
    const auto keep = impl_;
    keep->stop();
}

} // namespace quant::net

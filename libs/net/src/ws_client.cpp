#include "quant/net/ws_client.hpp"

#include <deque>
#include <exception>
#include <random>
#include <stdexcept>
#include <utility>

#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/websocket/stream.hpp>

#include "backoff.hpp"
#include "stream.hpp"

namespace quant::net {

namespace beast = boost::beast;
namespace websocket = beast::websocket;
using Clock = std::chrono::steady_clock;

struct WsClient::Impl : std::enable_shared_from_this<Impl> {
    struct Conn {
        std::uint32_t id;
        websocket::stream<Stream> ws;
        asio::steady_timer connect_timer;
        std::deque<std::string> out{}; // 排队要发的，最前面那条正在写
        bool open = false;
        bool got_frame = false;
        Clock::time_point opened_at{};
    };

    asio::io_context& io;
    asio::ssl::context& tls;
    WsConfig config;
    WsHandlers handlers;

    // cur 是正在用的连接（可能还在连）。next 只在换连接时有，这时 cur 一定是开着的。
    // 两个都不是自己的协程，醒来就直接退出。
    std::shared_ptr<Conn> cur, next;
    // 下一步要做的事只会有一件：重连、换连接，或者关掉换下来的旧连接。所以一个定时器够用，
    // 到点了看当时的状态决定做哪件（on_timer）。
    asio::steady_timer timer;
    unsigned failures = 0; // 连续失败次数
    std::uint32_t last_id = 0;
    std::mt19937_64 random{std::random_device{}()};
    bool silent = false; // 析构了，不许再回调

    Impl(asio::io_context& i, asio::ssl::context& t, WsConfig c, WsHandlers h)
        : io(i), tls(t), config(std::move(c)), handlers(std::move(h)), timer(i) {}

    bool alive(const std::shared_ptr<Conn>& c) const { return c == cur || c == next; }

    void arm(Clock::time_point when) {
        timer.expires_at(when);
        timer.async_wait([self = shared_from_this()](error_code ec) {
            // 已经到点、正排着队的那次是取消不掉的，所以再看一眼到点没有：
            // 重设过就还没到，撤掉的（disarm）是「永远」。
            if (ec || self->timer.expiry() > Clock::now())
                return;
            self->disarm();
            self->on_timer();
        });
    }
    void disarm() { timer.expires_at(Clock::time_point::max()); }

    void on_timer() {
        if (!cur)
            connect(cur);
        else if (!next)
            connect(next);
        else // 有 next 的时候，只有它收到第一条消息才会上闹钟
            drop(cur, "换到新连接");
    }

    void connect(std::shared_ptr<Conn>& slot) {
        auto c = std::make_shared<Conn>(
            Conn{.id = ++last_id,
                 .ws = websocket::stream<Stream>(Stream(io, tls, config.endpoint.tls)),
                 .connect_timer = asio::steady_timer(io)});
        slot = c;
        c->connect_timer.expires_after(config.connect_timeout);
        c->connect_timer.async_wait([self = shared_from_this(), c](error_code ec) {
            if (!ec && !c->open)
                self->drop(c, "连接超时");
        });
        asio::co_spawn(io, run(shared_from_this(), c), [](std::exception_ptr e) {
            if (e)
                std::rethrow_exception(e);
        });
    }

    static asio::awaitable<void> run(std::shared_ptr<Impl> self, std::shared_ptr<Conn> c) {
        const WsConfig& cfg = self->config;
        const std::string failed = co_await open(c->ws.next_layer(), cfg.endpoint);
        if (!self->alive(c))
            co_return;
        if (!failed.empty()) {
            self->drop(c, failed);
            co_return;
        }

        // 静默检测和定时 ping（每半个静默时长一次）用 Beast 自带的；
        // 对方发来的 ping 它在读的时候会自动回。
        websocket::stream_base::timeout timeout{};
        timeout.handshake_timeout = cfg.connect_timeout;
        timeout.idle_timeout = cfg.silence_timeout;
        timeout.keep_alive_pings = true;
        c->ws.set_option(timeout);
        c->ws.set_option(websocket::stream_base::decorator([](websocket::request_type& req) {
            req.set(beast::http::field::user_agent, "quant");
        }));
        c->ws.read_message_max(cfg.max_message);
        c->ws.text(true);

        error_code ec;
        websocket::response_type response;
        co_await c->ws.async_handshake(response, host_header(cfg.endpoint), cfg.target,
                                       asio::redirect_error(asio::use_awaitable, ec));
        if (!self->alive(c))
            co_return;
        if (ec) {
            // 被限频时服务器会用 429 之类的状态码拒绝升级，要让上层看得到
            std::string why = "WebSocket 握手失败：" + ec.message();
            if (ec == websocket::error::upgrade_declined)
                why += "（HTTP " + std::to_string(response.result_int()) + "）";
            self->drop(c, why);
            co_return;
        }
        c->connect_timer.cancel();
        c->open = true;
        c->opened_at = Clock::now();
        if (c == self->cur)
            self->arm_rotate();
        if (!self->silent)
            call_user(self->io, [&] { self->handlers.on_open(c->id); });

        beast::flat_buffer buffer;
        while (self->alive(c)) {
            co_await c->ws.async_read(buffer, asio::redirect_error(asio::use_awaitable, ec));
            const std::int64_t recv_ts = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count();
            if (!self->alive(c))
                co_return;
            if (ec) {
                self->drop(c, close_reason(*c, ec));
                co_return;
            }
            if (!c->got_frame) {
                c->got_frame = true;
                if (c == self->next)
                    self->arm(Clock::now() + self->config.rotate_overlap);
            }
            call_user(self->io, [&] {
                self->handlers.on_frame(
                    c->id, recv_ts,
                    {static_cast<const char*>(buffer.cdata().data()), buffer.cdata().size()});
            });
            buffer.consume(buffer.size());
        }
    }

    static std::string close_reason(Conn& c, const error_code& ec) {
        if (ec == websocket::error::closed)
            return "对方关闭：" + std::to_string(c.ws.reason().code) + " " +
                   std::string(c.ws.reason().reason.c_str());
        if (ec == beast::error::timeout)
            return "静默超时：对方没有任何数据，也不回 ping";
        return "读失败：" + ec.message();
    }

    void arm_rotate() {
        if (config.rotate_after.count() > 0)
            arm(cur->opened_at + config.rotate_after);
        else
            disarm();
    }

    void write(const std::shared_ptr<Conn>& c) {
        c->ws.async_write(asio::buffer(c->out.front()),
                          [self = shared_from_this(), c](error_code ec, std::size_t) {
                              if (!self->alive(c))
                                  return;
                              if (ec) {
                                  self->drop(c, "写失败：" + ec.message());
                                  return;
                              }
                              c->out.pop_front();
                              if (!c->out.empty())
                                  self->write(c);
                          });
    }

    bool send(std::uint32_t id, std::string text) {
        for (const auto& c : {cur, next}) {
            if (!c || c->id != id || !c->open)
                continue;
            c->out.push_back(std::move(text));
            if (c->out.size() == 1)
                write(c);
            return true;
        }
        return false;
    }

    // 一条连接结束，不管是什么原因、连没连上。先安排好下一步再回调，回调里可以 stop 或析构。
    void drop(const std::shared_ptr<Conn> c, const std::string& reason) {
        if (!alive(c))
            return;
        close(*c);
        if (c->open && Clock::now() - c->opened_at >= config.stable_after)
            failures = 0;
        const bool was_cur = c == cur;
        if (was_cur)
            cur = std::move(next);
        next.reset();

        if (!was_cur || !cur) // 换连接没换成，或者一条都不剩了：等一会儿再连
            arm(Clock::now() +
                backoff_delay(config.backoff_min, config.backoff_max, failures++, random()));
        else if (cur->open)
            arm_rotate();
        else
            disarm(); // 新的还在连，等它的结果
        if (!silent)
            call_user(io, [&] { handlers.on_close(c->id, reason); });
    }

    static void close(Conn& c) {
        c.ws.next_layer().close();
        c.connect_timer.cancel();
    }

    void stop() {
        disarm();
        std::exception_ptr first;
        for (const auto& c : {std::exchange(cur, nullptr), std::exchange(next, nullptr)}) {
            if (!c)
                continue;
            close(*c);
            if (silent)
                continue;
            try {
                handlers.on_close(c->id, "已停止");
            } catch (...) { // 先把剩下的那条也关掉再抛
                first = first ? first : std::current_exception();
            }
        }
        if (first)
            std::rethrow_exception(first);
    }
};

WsClient::WsClient(asio::io_context& io, asio::ssl::context& tls, WsConfig config,
                   WsHandlers handlers) {
    if (!handlers.on_open || !handlers.on_frame || !handlers.on_close)
        throw std::invalid_argument("三个回调都要给");
    if (config.silence_timeout.count() <= 0 || config.connect_timeout.count() <= 0 ||
        config.backoff_min.count() <= 0 || config.backoff_max < config.backoff_min)
        throw std::invalid_argument("超时和退避时长必须为正，且退避的上限不小于下限");
    impl_ = std::make_shared<Impl>(io, tls, std::move(config), std::move(handlers));
    impl_->connect(impl_->cur);
}

WsClient::~WsClient() {
    impl_->silent = true;
    impl_->stop();
}

bool WsClient::send(std::uint32_t conn, std::string text) {
    return impl_->send(conn, std::move(text));
}

void WsClient::stop() {
    const auto keep = impl_; // 回调里可能把客户端析构了
    keep->stop();
}

} // namespace quant::net

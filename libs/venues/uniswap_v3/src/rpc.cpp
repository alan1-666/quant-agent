#include "rpc.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include "quant/core/clock.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"

namespace quant::venues::uniswap_v3 {

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

Node parse_url(std::string_view url, std::int64_t calls_per_second) {
    // 报错里不带地址：里面可能有密钥
    auto bad = [] { return std::invalid_argument("节点地址的格式不对"); };
    Node n{.endpoint = {},
           .target = "/",
           // 桶要装得下行情最大的一批（不到 60 个）加上给下单留的
           .limiter = net::RateLimiter(std::max<std::int64_t>(calls_per_second, 100),
                                       calls_per_second, kSecond, core::mono_now_ns())};
    // 空白和换行多半是从密钥文件里带进来的。现在不拦，要到发请求时才炸
    if (std::ranges::any_of(url, [](char c) { return c <= ' ' || c > '~'; }))
        throw bad();
    if (url.starts_with("https://")) {
        url.remove_prefix(8);
    } else if (url.starts_with("http://")) {
        url.remove_prefix(7);
        n.endpoint.tls = false;
        n.endpoint.port = 80;
    } else {
        throw bad();
    }
    if (const auto slash = url.find('/'); slash != std::string_view::npos) {
        n.target = url.substr(slash);
        url = url.substr(0, slash);
    }
    if (const auto colon = url.find(':'); colon != std::string_view::npos) {
        const std::string_view port = url.substr(colon + 1);
        const auto [end, ec] =
            std::from_chars(port.data(), port.data() + port.size(), n.endpoint.port);
        if (ec != std::errc{} || end != port.data() + port.size() || n.endpoint.port == 0)
            throw bad();
        url = url.substr(0, colon);
    }
    // 没有路径、直接跟着 ?key= 的写法也不收：那样密钥会被当成主机名的一部分
    if (url.empty() || url.find_first_of("@?#") != std::string_view::npos)
        throw bad();
    n.endpoint.host = url;
    if (!n.endpoint.tls && url != "localhost" && url != "127.0.0.1")
        throw std::invalid_argument("节点必须用 https，只有本机的可以不加密");
    return n;
}

// HttpClient 的回调包成可以 co_await 的。
asio::awaitable<net::HttpResponse> send(net::HttpClient& client, net::HttpRequest request) {
    co_return co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                            void(net::HttpResponse)>(
        [&client](auto handler, net::HttpRequest r) {
            // std::function 要求能复制，处理函数只能移动，所以放进 shared_ptr
            auto h = std::make_shared<decltype(handler)>(std::move(handler));
            client.request(std::move(r), [h](net::HttpResponse response) {
                // 停掉之后再发请求，回调会当场来；绕一圈事件循环，协程才已经真的挂起了
                const auto ex = asio::get_associated_executor(*h);
                asio::post(ex, [h, response = std::move(response)]() mutable {
                    std::move (*h)(std::move(response));
                });
            });
        },
        asio::use_awaitable, std::move(request));
}

} // namespace

Shared::Shared(const std::vector<std::string>& urls, std::int64_t calls_per_second) {
    if (urls.empty() || calls_per_second <= 0 || calls_per_second > 1'000'000)
        throw std::invalid_argument("至少要一个节点，限频必须在 1 到 100 万之间");
    for (const std::string& url : urls)
        nodes.push_back(parse_url(url, calls_per_second));
}

asio::awaitable<void> sleep_for(std::int64_t ms) {
    asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::milliseconds(ms));
    co_await timer.async_wait(asio::use_awaitable);
}

Rpc::Rpc(asio::io_context& io, asio::ssl::context& tls, std::shared_ptr<Shared> shared,
         std::int64_t timeout_ms, int reserve)
    : shared_(std::move(shared)), timeout_(timeout_ms), reserve_(reserve) {
    for (const Node& n : shared_->nodes)
        clients_.push_back(std::make_unique<net::HttpClient>(
            io, tls, n.endpoint, net::HttpConfig{.max_body = 64 * 1024 * 1024}));
}

asio::awaitable<net::HttpResponse> Rpc::post_once(std::string body, int calls) {
    const std::size_t i = current_;
    net::RateLimiter& limiter = shared_->nodes[i].limiter;
    const std::int64_t begin = core::mono_now_ns();
    bool waited = false;
    while (limiter.wait_ns(calls + reserve_, core::mono_now_ns()) > 0) {
        waited = true;
        // 向上取整到毫秒。最多睡到超时：被节点封住一分钟时，不如早点换下一个
        const std::int64_t ms =
            limiter.wait_ns(calls + reserve_, core::mono_now_ns()) / 1'000'000 + 1;
        const std::int64_t left = timeout_.count() - (core::mono_now_ns() - begin) / 1'000'000;
        if (ms > left)
            co_return net::HttpResponse{.error = "被限频，等不到名额"};
        co_await sleep_for(ms);
    }
    limiter.try_acquire(calls, core::mono_now_ns()); // 刚看过，一定够
    if (waited) {
        stats().rate_limited.fetch_add(1, std::memory_order_relaxed);
        stats().rate_wait.record(core::mono_now_ns() - begin);
    }
    net::HttpResponse r =
        co_await send(*clients_[i], {.method = "POST",
                                     .target = shared_->nodes[i].target,
                                     .headers = {{"Content-Type", "application/json"}},
                                     .body = std::move(body),
                                     .timeout = timeout_});
    if (r.stopped)
        throw boost::system::system_error(asio::error::operation_aborted);
    if (r.outcome == net::Outcome::Ok)
        limiter.on_response(r.status, r.header("Retry-After"), core::mono_now_ns());
    r.body = redact(std::move(r.body));
    r.error = redact(std::move(r.error));
    co_return r;
}

asio::awaitable<std::string> Rpc::post(std::string body, int calls) {
    std::string why;
    for (std::size_t tried = 0; tried < size(); ++tried) {
        net::HttpResponse r = co_await post_once(body, calls);
        if (r.outcome == net::Outcome::Ok && r.status == 200)
            co_return std::move(r.body);
        why = r.outcome == net::Outcome::Ok ? "HTTP " + std::to_string(r.status) : r.error;
        next_node();
    }
    throw NodeError("节点都不通：" + why);
}

void Rpc::next_node() {
    if (size() == 1)
        return;
    current_ = (current_ + 1) % size();
    stats().node_switches.fetch_add(1, std::memory_order_relaxed);
}

std::string Rpc::redact(std::string text) const {
    // 节点可能只引用地址里的一段，所以按分隔符拆开，够长的每一段都当成密钥
    for (const Node& n : shared_->nodes)
        for (std::size_t from = 0; from < n.target.size();) {
            const std::size_t to = std::min(n.target.find_first_of("/?&=", from), n.target.size());
            if (to - from >= 8)
                for (std::size_t at;
                     (at = text.find(n.target.substr(from, to - from))) != std::string::npos;)
                    text.replace(at, to - from, "***");
            from = to + 1;
        }
    return text;
}

void Rpc::log(std::string text) {
    if (text == last_log_)
        return;
    std::fprintf(stderr, "uniswap_v3: %s\n", text.c_str());
    last_log_ = std::move(text);
}

void Rpc::stop() {
    for (auto& c : clients_)
        c->stop();
}

} // namespace quant::venues::uniswap_v3

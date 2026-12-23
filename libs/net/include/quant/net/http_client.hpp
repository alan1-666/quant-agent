#pragma once

// HTTP/1.1 客户端：对着一个服务器的一条长连接，请求排队，一个收完响应再发下一个。
// 要并行就建几个对象，例如查询和下单各用一个，查询慢了不会挡住下单。
//
// 线程：所有函数和回调都在跑 io_context 的那一个线程上；io_context 没在跑的时候也可以调。
//   别的线程要发请求，用 asio::post 投进来。io_context 要比客户端活得久。
//
// 不自动重发。请求一旦开始往外写，连接再断，就没法知道对方收没收到，重发会重复下单。
//   所以结果分三种（Outcome），下单的调用方按它决定是重发还是先查单。
//   还没写出去的请求留在队里，连接断了会自动重连再发。
//
// 用法：
//   auto tls = make_tls_context();
//   HttpClient http(io, tls, {.host = "fapi.binance.com"});
//   http.request({.target = "/fapi/v1/time"}, [](HttpResponse r) {
//       if (r.outcome != Outcome::Ok) ...  // r.error 说原因
//   });

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>

#include "quant/net/endpoint.hpp"

namespace quant::net {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
    std::string method = "GET"; // GET、POST、PUT、DELETE
    std::string target{};       // 路径和查询串，以 / 开头，特殊字符已经转义好
    Headers headers{};          // Host、Content-Length、User-Agent 自动带，不用填
    std::string body{};
    // 从调用 request 算起，排队、连接、等响应全包括。
    std::chrono::milliseconds timeout{10'000};
};

enum class Outcome {
    Ok,      // 收到了完整的响应。状态码可能是 4xx、5xx，要自己看
    NotSent, // 一个字节都没写出去，对方肯定没收到，可以重发
    Unknown, // 已经开始写，但没拿到完整的响应。对方可能执行了，也可能没有
};

struct HttpResponse {
    Outcome outcome = Outcome::NotSent;
    bool stopped = false; // 因为 stop 结束的
    int status = 0;       // Unknown 时如果已经收到响应头，这里也有值，说明对方收到了请求
    Headers headers{};
    std::string body{};
    std::string error{}; // 不是 Ok 的原因。不含请求的内容（查询串里有签名，头里有 Key）

    // 取一个响应头，名字不分大小写。没有返回空串。
    std::string_view header(std::string_view name) const;
};

struct HttpConfig {
    std::size_t max_body = 16 * 1024 * 1024; // 响应正文超过这么大就断开，请求报 Unknown
    // 闲置这么久就主动断开，下个请求再连。服务器一般闲置 60 秒以上才断，抢在它前面断，
    // 免得请求刚写出去连接正好被它关掉，落得一个「不知道收没收到」。
    std::chrono::milliseconds max_idle{50'000};
};

class HttpClient {
public:
    using Callback = std::function<void(HttpResponse)>;

    HttpClient(boost::asio::io_context& io, boost::asio::ssl::context& tls, Endpoint endpoint,
               HttpConfig config = {});
    // 直接断开，没完成的请求不再回调。需要它们的回调就先调 stop。
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // 每个请求恰好回调一次。除了 stop 之后再调的，都不会在 request 里面当场回调。
    // 回调里可以再发请求、调 stop、析构这个客户端。
    // 回调抛的异常会从 io_context::run 抛出来。客户端不受影响，接住之后继续 run 就行，
    // 排队的请求照发；不想让它们发出去，就在回调里先 stop 再抛。
    // 方法不认识，或者路径、头里有换行之类的非法字符，抛 std::invalid_argument。
    void request(HttpRequest req, Callback callback);

    // 断开连接，没完成的请求在返回之前全部回调（stopped = true），之后不会再有回调。
    // 回调抛了异常也会先回调完其余的，再从 stop 抛出第一个。
    // 可以重复调。stop 之后再 request，会当场回调「已停止」。
    void stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace quant::net

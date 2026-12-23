#pragma once

// 只听 127.0.0.1 的小 HTTP 服务（SSH 隧道进来看）：
//   GET  /metrics   Prometheus 文本
//   GET  /state     JSON
//   POST /cmd       运维命令，内容由各进程定
//
// 本机上的浏览器也能访问 127.0.0.1，所以要防恶意网页替人下命令：
//   Host 必须是本机的名字。防 DNS 重绑定：域名被改指到 127.0.0.1，但 Host 头还是那个域名。
//   POST 必须是 application/json，而且不能带 Origin。跨站的网页发这个类型要先发 OPTIONS 预检，
//   我们不回应，浏览器就不会真的发。

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <boost/asio/io_context.hpp>

namespace quant::app {

class LocalHttp {
public:
    // 都在 io 的线程上调。没给的那个地址回 404。
    struct Handlers {
        std::function<std::string()> metrics{}, state{};
        std::function<std::pair<unsigned, std::string>(const std::string& body)>
            command{}; // 状态码、正文
    };
    // 端口占用之类的问题在这里就抛。0 表示随便挑一个，测试用。
    LocalHttp(boost::asio::io_context& io, std::uint16_t port, Handlers handlers);
    ~LocalHttp(); // 先停 io，再析构

    void start();
    std::uint16_t port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quant::app

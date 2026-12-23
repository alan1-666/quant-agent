#pragma once

// 测试共用：跑一个 Guard，看它的端口、存盘和日志。
//
// Guard 要在 io 停下来之后析构，之后那个 io 不能再跑，所以每次「启动进程」都是一套新的 io。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <nlohmann/json.hpp>

#include "guard.hpp"
#include "process.hpp"
#include "quant/net/endpoint.hpp"
#include "quant/net/http_client.hpp"

namespace quant::guard::test {

using nlohmann::json;
using namespace std::chrono_literals;
using core::kMoneyOne;

// 每个测试一个空目录，测完删掉。
class Dir {
public:
    Dir() {
        const auto* t = testing::UnitTest::GetInstance()->current_test_info();
        path_ = std::filesystem::path(testing::TempDir()) /
                ("guard-" + std::string(t->test_suite_name()) + "-" + t->name());
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }
    ~Dir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    Dir(const Dir&) = delete;
    Dir& operator=(const Dir&) = delete;
    std::string operator/(const std::string& name) const { return (path_ / name).string(); }
    std::string str() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

// 跑事件循环直到条件成立，10 秒还不成立算失败。
template <class Pred> [[nodiscard]] bool run_until(boost::asio::io_context& io, Pred pred) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!pred()) {
        io.restart();
        if (io.run_one_until(deadline) == 0)
            return pred();
    }
    return true;
}

// 条件里要发 HTTP 请求的用这个：隔 10 毫秒看一次。紧着问会把本机的临时端口用光。
template <class Pred> [[nodiscard]] bool poll_until(boost::asio::io_context& io, Pred pred) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        io.restart();
        io.run_for(10ms);
    }
    return true;
}

// 等一个协程跑完，返回它的结果或者抛出它的异常。
template <class T> T run(boost::asio::io_context& io, boost::asio::awaitable<T> op) {
    std::optional<T> out;
    std::exception_ptr error;
    bool done = false;
    boost::asio::co_spawn(io, std::move(op), [&](std::exception_ptr e, T v) {
        error = e;
        out = std::move(v);
        done = true;
    });
    if (!run_until(io, [&] { return done; }))
        throw std::runtime_error("10 秒没有跑完");
    if (error)
        std::rethrow_exception(error);
    return std::move(*out);
}
inline void run(boost::asio::io_context& io, boost::asio::awaitable<void> op) {
    (void)run(io, [](auto inner) -> boost::asio::awaitable<int> {
        co_await std::move(inner);
        co_return 0;
    }(std::move(op)));
}

inline net::HttpResponse http(boost::asio::io_context& io, boost::asio::ssl::context& tls,
                              std::uint16_t port, net::HttpRequest request) {
    net::HttpClient client(io, tls, {.host = "127.0.0.1", .port = port, .tls = false});
    std::optional<net::HttpResponse> out;
    client.request(std::move(request), [&](net::HttpResponse r) { out = std::move(r); });
    EXPECT_TRUE(run_until(io, [&] { return out.has_value(); }));
    EXPECT_EQ(out.value_or(net::HttpResponse{}).error, "");
    return out.value_or(net::HttpResponse{});
}

// /metrics 里的一个数。没有这一行返回空串。
inline std::string metric(const std::string& page, const std::string& name) {
    const std::size_t at = page.find("\n" + name + " ");
    if (at == std::string::npos)
        return "";
    const std::size_t from = at + name.size() + 2;
    return page.substr(from, page.find('\n', from) - from);
}

} // namespace quant::guard::test

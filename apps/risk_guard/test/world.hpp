#pragma once

// 测试共用：跑一个 Guard，看它的端口、存盘和日志。
//
// Guard 要在 io 停下来之后析构，之后那个 io 不能再跑，所以每次「启动进程」都是一套新的 io。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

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
    // 名字每次都不一样：同一台机器上可能有几个人在跑同一条测试
    Dir() : path_((std::filesystem::path(testing::TempDir()) / "guard-XXXXXX").string()) {
        if (!::mkdtemp(path_.data()))
            throw std::runtime_error("建不了临时目录 " + path_);
    }
    ~Dir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    Dir(const Dir&) = delete;
    Dir& operator=(const Dir&) = delete;
    std::string operator/(const std::string& name) const { return path_ + "/" + name; }
    const std::string& str() const { return path_; }

private:
    std::string path_;
};

// 在它活着的时候，标准错误写进一个文件，随时能看写了什么。等一条日志出现，用它当条件。
class Log {
public:
    explicit Log(const Dir& dir) : path_(dir / "stderr.txt"), old_(::dup(STDERR_FILENO)) {
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);
        ::dup2(fd, STDERR_FILENO);
        ::close(fd);
    }
    ~Log() {
        ::dup2(old_, STDERR_FILENO);
        ::close(old_);
    }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    std::string text() const { return app::read_all(path_); }
    bool has(const std::string& part) const { return text().find(part) != std::string::npos; }

private:
    std::string path_;
    int old_;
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

// 守护写在自己目录里的口令。
inline std::string reset_token(const std::string& state_dir) {
    const std::string line = app::read_all(state_dir + "/reset_token");
    return line.substr(0, line.find('\n'));
}

inline net::HttpResponse post_cmd(boost::asio::io_context& io, boost::asio::ssl::context& tls,
                                  std::uint16_t port, const json& body) {
    return http(io, tls, port,
                {.method = "POST",
                 .target = "/cmd",
                 .headers = {{"Content-Type", "application/json"}},
                 .body = body.dump()});
}

// 和 qctl.sh 一样，reset 带上口令。
inline net::HttpResponse command(boost::asio::io_context& io, boost::asio::ssl::context& tls,
                                 std::uint16_t port, const std::string& state_dir,
                                 const std::string& cmd, const std::string& scope) {
    json body{{"cmd", cmd}, {"scope", scope}};
    if (cmd == "reset")
        body["token"] = reset_token(state_dir);
    return post_cmd(io, tls, port, body);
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

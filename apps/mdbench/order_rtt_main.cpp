// 练习项 X6：量币安测试网上 REST 和 WebSocket API 两种下单通道的往返。
//
//   order_rtt --credentials <600 权限的文件> [--symbol BTCUSDT] [--rounds 200] [--json]
//
// 凭证文件是 {"api_key":"…","secret":"…"}，要用测试网自己的 Key。没有换地址的参数：只连测试网。
// Ctrl-C 会先撤掉挂单再退出。退出码：0 正常，1 出错，2 参数或凭证不对。

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/signal_set.hpp>
#include <nlohmann/json.hpp>

#include "args.hpp"
#include "json_object.hpp"
#include "order_rtt.hpp"
#include "venue_config.hpp"

using namespace quant;
using namespace quant::mdbench;

namespace {

constexpr double kQuantiles[] = {0.5, 0.9, 0.99, 1.0};

void print(const char* name, const std::vector<std::int64_t>& samples) {
    std::printf("| %s | %zu |", name, samples.size());
    for (const double q : kQuantiles)
        std::printf(" %.2f |", static_cast<double>(quantile(samples, q)) / 1e6);
    std::printf("\n");
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    try {
        Args args(argc, argv, 1);
        OrderRttConfig config;
        const std::string path = args.text("--credentials", "");
        config.symbol = args.text("--symbol", config.symbol);
        config.rounds = static_cast<int>(args.integer("--rounds", config.rounds, 1, 100'000));
        const bool as_json = args.flag("--json");
        if (!args.rest().empty() || path.empty())
            throw std::invalid_argument("用法见 apps/mdbench/order_rtt_main.cpp 开头");
        const nlohmann::json secret = app::read_secret(path);
        app::JsonObject s(secret, "凭证文件");
        config.credentials = {.api_key = s.text("api_key"), .secret = s.text("secret")};
        s.done();

        bool stop = false;
        config.stop = &stop;
        boost::asio::io_context io;
        auto tls = net::make_tls_context();
        boost::asio::signal_set signals(io, SIGINT, SIGTERM);
        signals.async_wait([&](boost::system::error_code ec, int) { stop = !ec; });
        OrderRttReport r;
        std::exception_ptr failure;
        boost::asio::co_spawn(io, run_order_rtt(io, tls, config),
                              [&](std::exception_ptr e, OrderRttReport got) {
                                  failure = e;
                                  r = std::move(got);
                                  io.stop();
                              });
        io.run();
        if (failure)
            std::rethrow_exception(failure);
        if (as_json) {
            const auto channel = [](const OrderRttReport::Channel& c) {
                return nlohmann::json{
                    {"place_ns", c.place}, {"cancel_ns", c.cancel}, {"failed", c.failed}};
            };
            std::printf("%s\n",
                        nlohmann::json{{"rest", channel(r.rest)}, {"ws_api", channel(r.ws_api)}}
                            .dump()
                            .c_str());
            return 0;
        }
        std::printf(
            "| 往返（毫秒） | 样本 | p50 | p90 | p99 | 最大 |\n|---|---|---|---|---|---|\n");
        print("REST 下单", r.rest.place);
        print("WebSocket API 下单", r.ws_api.place);
        print("REST 撤单", r.rest.cancel);
        print("WebSocket API 撤单", r.ws_api.cancel);
        std::printf("\n失败：REST %d 次，WebSocket API %d 次%s%s\n", r.rest.failed, r.ws_api.failed,
                    r.last_error.empty() ? "" : "，最近一次：", r.last_error.c_str());
        return 0;
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "出错：%s\n", e.what());
        return 1;
    }
}

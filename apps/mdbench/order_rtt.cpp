#include "order_rtt.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/async_result.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "depth_books.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/fixed.hpp"
#include "quant/net/http_client.hpp"

namespace quant::mdbench {

namespace asio = boost::asio;
using asio::use_awaitable;
using core::mono_now_ns;
using venues::binance::Channel;
using venues::binance::Client;
using venues::binance::OrderInfo;
using venues::binance::Outcome;
using venues::binance::Result;

namespace {

constexpr int kMaxFailures = 10;
constexpr std::int64_t kMinuteNs = 60'000'000'000;

void require_testnet(const net::Endpoint& e) {
    for (const char* host : {"demo-fapi.binance.com", "testnet.binancefuture.com"})
        if (e.host == host && e.tls)
            return;
    if (e.host == "localhost" || e.host == "127.0.0.1")
        return;
    throw std::invalid_argument("只许连币安测试网，不许连 " + e.host);
}

// 把「传一个回调」的接口变成可以 co_await 的。结果先投递回事件循环再继续，
// 这样协程不会在客户端自己的回调里往下跑（它不许在回调里析构）。
template <class T, class Start> asio::awaitable<T> call(asio::io_context& io, Start start) {
    return asio::async_initiate<const asio::use_awaitable_t<>&, void(T)>(
        [&io, start = std::move(start)](auto handler) mutable {
            const auto h = std::make_shared<decltype(handler)>(std::move(handler));
            start([&io, h](T value) {
                asio::post(io, [h, value = std::move(value)]() mutable {
                    std::move (*h)(std::move(value));
                });
            });
        },
        use_awaitable);
}

asio::awaitable<void> pause(asio::io_context& io, std::chrono::nanoseconds d) {
    asio::steady_timer t(io, d);
    co_await t.async_wait(use_awaitable);
}

template <class T> T value_of(Result<T> r, const char* what) {
    if (r.outcome != Outcome::Ok)
        throw std::runtime_error(std::string(what) + "失败：" + r.error);
    return std::move(r.value);
}

asio::awaitable<core::Instrument> find_instrument(asio::io_context& io, asio::ssl::context& tls,
                                                  const OrderRttConfig& c) {
    net::HttpClient http(io, tls, c.rest);
    const auto r = co_await call<net::HttpResponse>(
        io, [&](auto done) { http.request({.target = "/fapi/v1/exchangeInfo"}, std::move(done)); });
    if (r.outcome != net::Outcome::Ok || r.status != 200)
        throw std::runtime_error("拉不到品种信息：" + r.error + "，状态码 " +
                                 std::to_string(r.status));
    for (const auto& in : parse_exchange_info(r.body))
        if (in.symbol == c.symbol)
            co_return in;
    throw std::runtime_error("测试网没有这个品种：" + c.symbol);
}

// 最新价的八成，买单：离盘口很远，不会成交。数量刚好过最小名义价值。
core::OrderRequest far_order(const core::Instrument& in, std::int64_t last) {
    core::OrderRequest o{};
    o.instrument_id = in.id;
    o.side = core::Side::Buy;
    o.kind = core::OrderKind::PostOnly;
    o.price = core::floor_to_step(last / 5 * 4, in.tick);
    if (o.price <= 0)
        throw std::runtime_error("最新价太小，算不出挂单价");
    const core::Money one_lot = core::notional(o.price, in.price_exp, in.lot, in.qty_exp);
    if (one_lot <= 0)
        throw std::runtime_error("一手的名义价值是 0");
    o.qty = (in.min_notional / one_lot + 1) * in.lot;
    return o;
}

} // namespace

std::int64_t quantile(std::vector<std::int64_t> samples, double q) {
    if (samples.empty())
        return 0;
    std::ranges::sort(samples);
    const auto rank = static_cast<std::size_t>(std::ceil(q * static_cast<double>(samples.size())));
    return samples[std::clamp<std::size_t>(rank, 1, samples.size()) - 1];
}

asio::awaitable<OrderRttReport> run_order_rtt(asio::io_context& io, asio::ssl::context& tls,
                                              OrderRttConfig config) {
    require_testnet(config.rest);
    require_testnet(config.ws_api);
    if (config.rounds <= 0 || config.warmup < 0)
        throw std::invalid_argument("对数要大于 0");
    const core::Instrument in = co_await find_instrument(io, tls, config);

    const auto client = [&](Channel channel) {
        return std::make_unique<Client>(
            io, tls,
            venues::binance::ClientConfig{.rest = config.rest,
                                          .ws_api = config.ws_api,
                                          .channel = channel,
                                          .instruments = {in},
                                          .accounts = {config.credentials}});
    };
    const std::array clients{client(Channel::Rest), client(Channel::WsApi)};
    OrderRttReport report;
    const std::array channels{&report.rest, &report.ws_api};

    const auto connected = [&]() -> asio::awaitable<void> {
        const std::int64_t deadline = mono_now_ns() + 30'000'000'000;
        while (!clients[0]->healthy() || !clients[1]->healthy()) {
            if (mono_now_ns() > deadline)
                throw std::runtime_error("30 秒都没连上测试网");
            co_await pause(io, std::chrono::milliseconds(20));
        }
    };
    const auto leftovers = [&]() -> asio::awaitable<std::size_t> {
        const auto all = value_of(co_await call<Result<std::vector<OrderInfo>>>(
                                      io, [&](auto cb) { clients[0]->open_orders(0, cb); }),
                                  "查挂单");
        co_return static_cast<std::size_t>(
            std::ranges::count(all, config.symbol, &OrderInfo::symbol));
    };

    co_await connected();
    // 收尾是撤掉这个品种的全部挂单，所以开始前必须一张都没有，免得撤掉别人的
    if (co_await leftovers() != 0)
        throw std::runtime_error(config.symbol + " 上已经有挂单，先自己处理掉再跑");
    const std::int64_t now = clients[0]->server_now_ns() / kMinuteNs * kMinuteNs;
    const auto bars = value_of(
        co_await call<Result<std::vector<core::Kline>>>(
            io, [&](auto cb) { clients[0]->klines(in.id, now - 10 * kMinuteNs, now, cb); }),
        "查最新价");
    if (bars.empty())
        throw std::runtime_error("最近 10 分钟没有 K 线，不知道最新价");
    core::OrderRequest order = far_order(in, bars.back().close);
    auto next_id = static_cast<std::uint64_t>(core::utc_now_ns() / 1'000);

    std::exception_ptr failure; // catch 里不能 co_await，先记下来
    try {
        std::mt19937 rng(6); // 每次运行的先后次序相同
        int failed = 0;
        for (int i = 0; i < config.warmup + config.rounds; ++i) {
            const bool ws_first = rng() % 2 == 0;
            for (const int turn : {0, 1}) {
                if (config.stop && *config.stop)
                    break;
                const std::size_t k = (turn == 0) == ws_first ? 1 : 0;
                order.cl_id = ++next_id;
                // 收表在客户端的回调里，不含投递回协程的时间
                std::int64_t begin = mono_now_ns(), end = 0;
                const auto placed = co_await call<Result<OrderInfo>>(io, [&](auto cb) {
                    clients[k]->place(0, order, [&end, cb](Result<OrderInfo> r) {
                        end = mono_now_ns();
                        cb(std::move(r));
                    });
                });
                const std::int64_t place = end - begin;
                const bool live =
                    placed.outcome == Outcome::Ok && placed.value.state == OrderInfo::State::Open;
                std::string error = placed.outcome == Outcome::Ok ? "单子没有挂住" : placed.error;
                bool ok = false;
                std::int64_t cancel = 0;
                if (live) {
                    co_await pause(io, config.gap);
                    begin = mono_now_ns();
                    const auto gone = co_await call<Result<OrderInfo>>(io, [&](auto cb) {
                        clients[k]->cancel(0, in.id, order.cl_id, [&end, cb](Result<OrderInfo> r) {
                            end = mono_now_ns();
                            cb(std::move(r));
                        });
                    });
                    cancel = end - begin;
                    ok = gone.outcome == Outcome::Ok;
                    error = gone.error;
                }
                if (!ok) {
                    ++channels[k]->failed;
                    report.last_error = error;
                    if (++failed >= kMaxFailures)
                        throw std::runtime_error("失败了 " + std::to_string(failed) +
                                                 " 次，最近一次：" + error);
                    co_await pause(io, config.gap);
                    co_await connected();
                } else if (i >= config.warmup) {
                    channels[k]->place.push_back(place);
                    channels[k]->cancel.push_back(cancel);
                }
                co_await pause(io, config.gap);
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    // 收尾。结果不明的请求可能还在路上，等它过期了再撤，撤完核对。
    if (report.rest.failed + report.ws_api.failed > 0)
        co_await pause(io, config.settle);
    bool clean = false;
    std::string why = "还有挂单";
    for (int i = 0; i < 5 && !clean; ++i) {
        if (i > 0)
            co_await pause(io, std::chrono::seconds(1));
        try {
            value_of(co_await call<Result<venues::binance::None>>(
                         io, [&](auto cb) { clients[0]->cancel_all(0, config.symbol, cb); }),
                     "全撤");
            clean = co_await leftovers() == 0;
        } catch (const std::runtime_error& e) {
            why = e.what();
        }
    }
    if (!clean)
        throw std::runtime_error("没能撤干净，去测试网上看一眼 " + config.symbol + "：" + why);
    if (failure)
        std::rethrow_exception(failure);
    co_return report;
}

} // namespace quant::mdbench

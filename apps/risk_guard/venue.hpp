#pragma once

// 守护进程眼里的一个交易账户：看、撤、平、核对，四件事。三家各写一个薄的适配，
// 都是在 libs/venues 的请求客户端上包一层，不经过网关，也没有订单状态。
//
// 线程：全部在跑 io_context 的那一个线程上。同一个账户的看、撤、平一次只做一件，由上层保证；
// 核对可以和它们同时进行，halt 随时可以调。
// 出错一律抛 std::exception，原因里不含凭证。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/append.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "quant/core/clock.hpp"
#include "quant/core/fixed.hpp"
#include "quant/venues/binance/gateway.hpp"
#include "quant/venues/hyperliquid/gateway.hpp"
#include "quant/venues/uniswap_v3/gateway.hpp"

namespace quant::guard {

namespace asio = boost::asio;

struct Position {
    std::string symbol;
    std::string qty;        // 带符号的十进制，给人看。数量都不知道时是空的
    core::Money notional{}; // 按标记价的市值，正数。算不出来是 0
};

struct View {
    std::int64_t time_ns{}; // 交易所的时间（UTC）。判断跨日用它，本机的钟被拨动也不受影响
    core::Money equity{};
    std::vector<Position> positions; // 只有要平的。小到交易所不收的零头不算
};

struct Flattened {
    std::string why{}; // 没平成的原因，给人看，可以是空的。平没平完不看它，要再 look 一次
    // 有单子进了撮合，但是价格带以内的对手单不够。只有这时放宽价格带才有用；
    // 单子被拒、没发出去的，放宽了只会让下一张成交得更差
    bool thin = false;
};

class Venue {
public:
    virtual ~Venue() = default;
    virtual asio::awaitable<View> look() = 0;
    // 撤掉全部挂单，并且再查一遍确认没有了。做不到就抛。
    // settled：上一轮已经看到又没有挂单、又没有持仓。查一次很贵的场所可以隔久一点再查。
    virtual asio::awaitable<void> cancel_all(bool settled) = 0;
    // 按上一次 look 看到的持仓，每个品种发一张只减仓的吃单，最多比现价差 band（10^-8）。
    // 返回时发出去的每张单都已经有了确定的结果，所以再调一次不会重复下单。
    virtual asio::awaitable<Flattened> flatten(std::int64_t band) = 0;
    // 人解锁了：正在走的 cancel_all、flatten 不再发新的单，尽快返回。没在走就什么都不做。
    // 已经发出去的收不回来。
    virtual void halt() = 0;
    // 真要动手时动不动得了：Key 有没有权限、账户模式对不对、白名单里的品种存不存在、gas 够不够。
    // 平时不动手，这些坏了看不出来，所以要定时核对。用自己的连接，卡住了不耽误上面几个。
    virtual asio::awaitable<void> check() = 0;
};

// 都只取配置里的第一个账户。symbols 是白名单，check 用。
std::unique_ptr<Venue> make_binance(asio::io_context& io, asio::ssl::context& tls,
                                    venues::binance::Config config, std::set<std::string> symbols);
// 一个锁住的 Hyperliquid 账户，确认过没有挂单也没有持仓之后，隔这么久才再列一次挂单。
// 列一次要 20 权重，查账户只要 2。每一轮都列，会把同一进程里别的账户的额度用光。
inline constexpr std::chrono::nanoseconds kHyperliquidListEvery = std::chrono::seconds(30);
// 限频按出口 IP 算，几个账户共用一个 throttle。list_every 只有测试改它。
std::unique_ptr<Venue>
make_hyperliquid(asio::io_context& io, asio::ssl::context& tls, venues::hyperliquid::Config config,
                 std::set<std::string> symbols,
                 std::shared_ptr<venues::hyperliquid::Throttle> throttle,
                 std::chrono::nanoseconds list_every = kHyperliquidListEvery);
// 流水文件在这里打开并加锁，被别的进程占着就抛。journal_dir 要已经在了。
std::unique_ptr<Venue> make_uniswap(asio::io_context& io, asio::ssl::context& tls,
                                    venues::uniswap_v3::Config config);

// 守护进程自己的订单号：最高位是 1，后面是微秒时间，同一微秒里往后加一。
// trader 的订单号高 32 位是启动秒数，2038 年之前最高位都是 0，所以两边不会撞。
// 重启之后时间更晚，也不会和上一次运行的撞，不用存盘。
inline std::uint64_t next_order_id() {
    static std::uint64_t last = 0;
    last = std::max(last + 1, std::uint64_t{1} << 63 |
                                  static_cast<std::uint64_t>(core::utc_now_ns() / 1'000));
    return last;
}

inline asio::awaitable<void> sleep_for(std::chrono::nanoseconds d) {
    asio::steady_timer t(co_await asio::this_coro::executor, d);
    co_await t.async_wait(asio::use_awaitable);
}

// 客户端是回调式的，这里换成协程里等。start 收到一个回调，只有第一次调它算数，
// 所以 halt 可以抢在客户端前面调。
// 结果先投递再恢复协程：不在客户端自己的回调里往下跑，这样后面可以放心换掉客户端。
template <class T, class Start> asio::awaitable<T> wait_for(Start start) {
    return asio::async_initiate<const asio::use_awaitable_t<>, void(T)>(
        [](auto handler, Start go) {
            // std::function 要能拷贝，协程的句柄只能移动
            auto h = std::make_shared<std::optional<decltype(handler)>>(std::move(handler));
            go([h](T result) {
                if (!*h)
                    return;
                auto resume = std::move(**h);
                h->reset();
                asio::post(asio::append(std::move(resume), std::move(result)));
            });
        },
        asio::use_awaitable, std::move(start));
}

// 把几个原因拼成一句。
inline void add_reason(std::string& all, const std::string& why) {
    all += (all.empty() ? "" : "；") + why;
}

} // namespace quant::guard

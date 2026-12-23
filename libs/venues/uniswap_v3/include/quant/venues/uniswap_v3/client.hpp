#pragma once

// 一个钱包的下单客户端：查资产、把一张单从检查一直做到上链。网关在它上面加行情和命令队列；
// 独立的 risk-guard 不经过 trader，直接用它。
//
// 协程写法，全部在跑 io_context 的那一个线程上。同一个对象上，resume、execute、flatten、wallet
// 一次只能有一个在走；cancel 和 lookup 随时可以调。
//
// 同步用法（risk-guard）：
//   asio::io_context io;
//   auto tls = net::make_tls_context();
//   Client client(io, tls, config, account_id);   // journal_dir 要和 trader 用的不是同一个
//   run_sync(io, client.check_setup());
//   Wallet w = run_sync(io, client.wallet());
//   while (run_sync(io, client.flatten(500'000, my_id++, print))) // 最多比现价差 0.5%
//       ...;                                   // 按回报决定接着卖、放宽 band，还是报警
//
// 链上没有挂单，所以没有「撤掉全部挂单」。trader 可能有一笔在途：flatten 照样发，用的是同一个
// nonce，两笔只有一笔能上链，不会重复卖。输了收到 NotFound，重新调一次就是。

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/use_future.hpp>

#include "quant/core/msg.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"
#include "quant/venues/uniswap_v3/gateway.hpp"

namespace quant::venues::uniswap_v3 {

struct Shared;

// 金额都是 10^-8 美元（把 USDC 当 1 美元）。
struct Wallet {
    std::uint64_t block{};
    std::int64_t time_s{};     // 这个块的时间
    std::int64_t price{};      // 池内价格，raw
    std::int64_t position{};   // WETH 的数量，raw。不到一个最小单位的零头不算
    core::Money cash{};        // USDC
    core::Money equity{};      // cash + 持仓的市值。不含付 gas 用的 ETH
    core::Money gas_balance{}; // 付 gas 用的 ETH 值多少钱
};

class Client {
public:
    // 收到的是 Exec 或 NotFound。
    using Report = std::function<void(const core::Msg&)>;

    // 流水文件在这里打开并加锁。shared 是限频和统计，几个客户端可以共用，不给就自己建。
    Client(boost::asio::io_context& io, boost::asio::ssl::context& tls, const Config& config,
           std::uint32_t account_id, std::shared_ptr<Shared> shared = nullptr);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    std::string address() const;

    // 链号、池子、代币、路由和配置对不对得上。对不上抛 std::runtime_error，节点不通抛 NodeError。
    boost::asio::awaitable<void> check_setup();
    // 节点都不行抛 NodeError。
    boost::asio::awaitable<Wallet> wallet();

    // 上次退出时还有一笔没有结果的，接着查到有结果为止，只查不重发。没有就马上返回。
    // 下第一张单、拿第一份快照之前必须先做完它。
    boost::asio::awaitable<void> resume(Report report);
    // 做完一张单。返回时一定已经有了最终结果，并且报过了（唯一的例外：回执和订单对不上，
    // 不报，等人来看）。节点断了就一直等，直到查清楚。
    boost::asio::awaitable<void> execute(core::OrderRequest order, Report report);
    // 紧急平仓：卖掉持仓，最低价是现价 × (1 − band)，band 是 10^-8。没有可卖的返回 false。
    // 只认 band，不受品种的单笔冲击上限约束。band 以内卖不掉就不卖（Rejected 或 Canceled），
    // 要由调用方放宽。一次最多卖 max_allowance_base 那么多，所以要调到返回 false 为止。
    boost::asio::awaitable<bool> flatten(std::int64_t band, std::uint64_t cl_id, Report report);

    // 正在做这张单，而且还没签名：答应撤，之后会报 Canceled。否则返回 false。
    bool cancel(std::uint64_t cl_id);
    // 查一张单现在能说什么：Exec 或 NotFound。已经报过成交，或者现在说不准，返回空。
    std::optional<core::Msg> lookup(const core::OrderRequest& order) const;

    void stop(); // 没做完的以 operation_aborted 结束。在途的那笔记在流水里，下次 resume

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 在当前线程上跑到 op 有结果为止。只能在没有别人跑这个 io_context 时用。
template <class T> T run_sync(boost::asio::io_context& io, boost::asio::awaitable<T> op) {
    std::future<T> result = boost::asio::co_spawn(io, std::move(op), boost::asio::use_future);
    while (result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        io.restart();
        io.run_one();
    }
    return result.get();
}

} // namespace quant::venues::uniswap_v3

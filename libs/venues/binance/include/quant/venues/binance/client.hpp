#pragma once

// 币安 U 本位永续的请求客户端：签名、限频、发请求、解析，结果用回调给出。不记订单状态。
// 网关在它上面加状态；risk-guard 直接用它，不经过 trader。
//
// 线程：和 net::HttpClient 一样，全部函数和回调都在跑 io_context 的那一个线程上。
//
// 一个对象管同一个出口 IP 上的全部账户：币安的请求权重按 IP 算，几个账户必须共用一个桶；
// 下单次数按账户算，各有各的桶。账户用下标指，顺序和构造时给的一样。
//
// 超限就在本地排队。排队时撤单和死人开关在最前，然后是只减仓的单、普通的单、查询，补行情最后。
// 被 429、418 挡回来的请求对方肯定没执行，放回原位等解封；其他失败都不自动重发，交给调用方。
//
// 用法（risk-guard 平仓）：
//   Client c(io, tls, {.instruments = all, .accounts = {{key, secret}}});
//   c.snapshot(0, [&](Result<Snapshot> r) {
//       if (r.outcome != Outcome::Ok) ...           // 稍后重来
//       for (const Position& p : r.value.positions) // 保护价按 p.mark 加减价格带算好、对齐 tick
//           c.place(0, {.cl_id = id++, .instrument_id = p.instrument_id, .side = ..., .kind = Ioc,
//                       .price = limit, .qty = abs(p.position), .reduce_only = true}, ...);
//   });

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "quant/core/histogram.hpp"
#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "quant/net/endpoint.hpp"
#include "quant/venues/binance/parser.hpp"

namespace quant::venues::binance {

struct Credentials {
    std::string api_key, secret;
};

// 下单和撤单走哪条路。其他请求都走 REST。
enum class Channel { Rest, WsApi };

struct ClientConfig {
    // 主网地址，2026-12-23 对着官方文档核实。
    // 测试网：demo-fapi.binance.com，WebSocket API 是 testnet.binancefuture.com。
    net::Endpoint rest{.host = "fapi.binance.com"};
    net::Endpoint ws_api{.host = "ws-fapi.binance.com"};
    Channel channel = Channel::Rest;
    std::vector<core::Instrument> instruments{};
    std::vector<Credentials> accounts{};
};

enum class Outcome {
    Ok,       // 对方执行了，value 有值
    NotSent,  // 确定没发出去
    Rejected, // 对方明确拒绝，没有执行。code 是币安的错误码，对方没给就是 0
    Unknown,  // 不知道执行没有：超时、断线、HTTP 5xx、应答看不懂。下单绝不能重发，要查单
};

template <class T> struct Result {
    Outcome outcome = Outcome::Unknown;
    T value{};
    int code = 0;
    std::string error{}; // 不含 Key 和签名
};
template <class T> using Callback = std::function<void(Result<T>)>;
struct None {};

// 币安的错误码里要特别处理的几个。
inline constexpr int kUnknownOrder = -2011; // 撤单：没有这张活着的单
inline constexpr int kNoSuchOrder = -2013;  // 查单：没有这张单
// 请求发出去这么久之后对方就不再受理。查不到一张单，要等过了这个时间才能当真。
inline constexpr std::chrono::milliseconds kRecvWindow{5'000};

struct Snapshot {
    AccountInfo account;
    std::vector<Position> positions; // 只有非零的
};

struct SymbolSettings {
    bool isolated{};
    int leverage{};
};
struct Settings {
    bool can_trade{};
    bool hedge_mode{};   // 双向持仓
    bool multi_assets{}; // 联合保证金：总额会折成美元，不再是 USDT
    bool fee_burn{};     // 用 BNB 付手续费
    std::map<std::string, SymbolSettings> symbols;
};

// 计数和直方图。io 线程写，别的线程可以读。
struct ClientStats {
    core::Histogram queue_wait;            // 提交 → 交给连接：限频等待加上等前一个请求
    core::Histogram sign;                  // 收到下单撤单命令 → 签好名交给连接，包含上面的等待
    core::Histogram order_rtt;             // 下单请求交给连接 → 收到结果
    std::atomic<std::uint64_t> limited{0}; // 收到 429、418 的次数
    std::atomic<std::uint64_t> ws_api_reconnects{0}; // 下单用的 WebSocket 断开次数
};

class Client {
public:
    // 品种必须是 USDT 本位永续，凭证只能是字母和数字，否则抛 std::invalid_argument。
    Client(boost::asio::io_context& io, boost::asio::ssl::context& tls, ClientConfig config);
    // 直接断开，没完成的不再回调。不能在它自己的回调里析构。
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // ---- 交易 ----
    // 品种不在配置里，抛 std::invalid_argument（下面几个也是）。
    // received_ns 是收到命令时的单调时钟，只用来计时；0 = 现在。
    void place(std::size_t account, const core::OrderRequest& order, Callback<OrderInfo> cb,
               std::int64_t received_ns = 0);
    // 把还在本地排队的下单请求拿掉。true：拿掉了，它确定没发出去，也不会再回调。
    bool withdraw(std::size_t account, std::uint64_t cl_id);
    void cancel(std::size_t account, std::uint32_t instrument_id, std::uint64_t cl_id,
                Callback<OrderInfo> cb, std::int64_t received_ns = 0);
    // 撤掉一个品种的全部挂单。用品种代码，这样表里没有的品种也能撤。
    void cancel_all(std::size_t account, const std::string& symbol, Callback<None> cb);
    // 死人开关：这么久没有再调，币安就撤掉这个品种的全部挂单。0 = 关掉。
    void countdown(std::size_t account, std::uint32_t instrument_id, std::chrono::milliseconds t,
                   Callback<None> cb);

    // ---- 查询 ----
    void query(std::size_t account, std::uint32_t instrument_id, std::uint64_t cl_id,
               Callback<OrderInfo> cb);
    void open_orders(std::size_t account, Callback<std::vector<OrderInfo>> cb); // 全部品种
    void trades(std::size_t account, std::uint32_t instrument_id, std::int64_t order_id,
                Callback<std::vector<Trade>> cb);
    void snapshot(std::size_t account, Callback<Snapshot> cb);
    void settings(std::size_t account, Callback<Settings> cb);

    // ---- 用户数据流 ----
    // 账户现在有效的 listenKey：有就返回它并续期 60 分钟，没有就新建。续期也用它，不用 PUT：
    // 和自己正连着的那个比一比，才知道有没有被换掉。
    void listen_key(std::size_t account, Callback<std::string> cb);

    // ---- 公开行情 ----
    // 开盘时间在 [from_ns, to_ns) 的 1 分钟线，一次最多 1000 根，从 from_ns 数起。
    void klines(std::uint32_t instrument_id, std::int64_t from_ns, std::int64_t to_ns,
                Callback<std::vector<core::Kline>> cb);
    // 结算时刻不早于 from_ns 的，一次最多 200 条，从 from_ns 数起。要全部就从最后一次之后接着要，
    // 直到没有新的。
    void funding_rates(std::uint32_t instrument_id, std::int64_t from_ns,
                       Callback<std::vector<core::Funding>> cb);

    // REST 走得通，下单用的 WebSocket（如果用）也连着。连不上、对时失败（维护时全部接口都回 503）、
    // 被 429、418 封着，都算不通；之后自己每秒对一次时，对上了才算恢复。
    bool healthy() const;
    // 币安现在的时间，按最近一次对时推算。还没对过时返回 0。
    std::int64_t server_now_ns() const;
    // 断开，没完成的不再回调。可以重复调。
    void stop();
    const ClientStats& stats() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace quant::venues::binance

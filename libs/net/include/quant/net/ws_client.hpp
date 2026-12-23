#pragma once

// WebSocket 客户端：断了自动重连，定时换连接，收到的每条消息带上连接编号和收到时间。
//
// 线程：和 HttpClient 一样，所有函数和回调都在跑 io_context 的那一个线程上，
//   别的线程用 asio::post 投进来，io_context 要比客户端活得久。
//
// 连接编号从 1 开始，每次尝试连接（包括没连上的）用一个新的。每个编号的回调顺序是：
//   连上了：on_open 一次 → on_frame 若干 → on_close 一次
//   没连上：只有 on_close 一次
//
// 换连接时两条连接会同时有数据，同一条行情可能收到两遍，由上层按内容去重。
// 订阅跟着连接走：每次 on_open 都要在那条连接上重新发订阅。
//
// 用法：
//   WsClient ws(io, tls, {.endpoint = {.host = "fstream.binance.com"}, .target = "/ws"},
//               {.on_open = [&](std::uint32_t conn) { (void)ws.send(conn, subscribe_json); },
//                .on_frame = [&](std::uint32_t conn, std::int64_t recv_ts, std::string_view f) {},
//                .on_close = [&](std::uint32_t conn, const std::string& reason) {}});

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <boost/asio/io_context.hpp>

#include "quant/net/endpoint.hpp"

namespace quant::net {

struct WsConfig {
    Endpoint endpoint{};
    std::string target = "/";
    // 从开始解析域名到 WebSocket 握手完成，最多这么久。
    std::chrono::milliseconds connect_timeout{10'000};
    // 静默判定：对方一直没动静（包括不回 ping），经过这个时长的一半到一倍之间就断开重连。
    // 每隔一半时长发一个 ping，到下一次该发时还什么都没收到就断。
    // 所以它只能发现连接死了，发现不了「连接活着但行情停了」，后者由上层按行情时间判断。
    std::chrono::milliseconds silence_timeout{20'000};
    // 重连等待：第 n 次连续失败后等 backoff_min × 2^n，封顶 backoff_max，再随机减去最多一半，
    // 免得很多客户端同时断、又同时连回去。
    std::chrono::milliseconds backoff_min{500};
    std::chrono::milliseconds backoff_max{30'000};
    // 连上并撑过这么久才算稳定，失败次数清零。一连上就被踢的情况不能清零，否则会一直猛连。
    std::chrono::milliseconds stable_after{30'000};
    // 连上这么久之后主动换一条新的，0 = 不换。
    std::chrono::milliseconds rotate_after{0};
    // 换连接时，新连接收到第一条消息之后，旧的再留这么久才关。第一条消息往往只是订阅确认，
    // 而且两条连接的快慢不一样，马上关旧的可能漏掉几条。
    std::chrono::milliseconds rotate_overlap{5'000};
    std::size_t max_message = 16 * 1024 * 1024; // 单条消息超过这么大就断开重连
};

struct WsHandlers {
    std::function<void(std::uint32_t conn)> on_open;
    // frame 是一条完整的消息（分片已经拼好），只在回调期间有效。
    // recv_ts 是读完这条消息的那一刻的本机时间，UTC 纳秒。
    std::function<void(std::uint32_t conn, std::int64_t recv_ts, std::string_view frame)> on_frame;
    // 换连接关掉旧的、stop 关掉的，也会来这里。
    std::function<void(std::uint32_t conn, const std::string& reason)> on_close;
};

class WsClient {
public:
    // 构造完就开始连。三个回调都要给，不给抛 std::invalid_argument。
    // 回调不会在构造函数里触发；回调里可以调 send、stop、析构这个客户端；
    // 回调抛的异常会从 io_context::run 抛出来。连接不受影响，接住之后继续 run，后面的消息
    // 照样来；抛异常的那条消息不会再给一遍。
    WsClient(boost::asio::io_context& io, boost::asio::ssl::context& tls, WsConfig config,
             WsHandlers handlers);
    // 直接断开，不再有任何回调。
    ~WsClient();
    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    // 在指定的连接上发一个文本帧，排队依次发。连接没开着返回 false。
    // 返回 true 只表示排上了；之后来了这条连接的 on_close，就不知道对方收没收到。
    [[nodiscard]] bool send(std::uint32_t conn, std::string text);

    // 断开并不再重连。还在的连接在返回之前各收到一次 on_close，之后不会再有回调。可以重复调。
    // on_close 抛了异常也会先关完，再从 stop 抛出第一个。
    void stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace quant::net

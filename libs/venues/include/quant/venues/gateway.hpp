#pragma once

// 一个交易场所的接入。trader 只认这个接口；币安、Hyperliquid、Uniswap、测试用的假场所各实现一份。
//
// 线程约定：
//   一个 Gateway 有且只有一个 io 线程，由 start 拉起、stop 收掉。
//   sink 的所有函数只在这个 io 线程上调用，所以下游的队列只有一个生产者。
//   send 可以在别的线程调（内部用 asio::post 投递），不阻塞。
//
// 行为约定（各家都要做到，trader 不替它兜底）：
//   1 分钟线按品种严格递增，不漏、不重；断线期间缺的用 REST 补齐后再接实时的（backfill = 1）。
//   行情陈旧、恢复、场所不可用，都发 MdStatus。
//   每个 New 至少有一条回报；拿不准订单状态时不猜，等 core 发 Query。
//   重复的成交回报只发一次。
//   凭证只在构造时传入，不出现在日志、异常信息和回报里。

#include <cstdint>
#include <span>
#include <string_view>

#include "quant/core/msg.hpp"

namespace quant::venues {

class EventSink {
public:
    virtual ~EventSink() = default;
    virtual void on_event(const core::Msg& msg) = 0;
    // 收到的原始帧，录制用。conn 是连接的编号，由各家自己定。默认不要。
    virtual void on_raw(std::int64_t /*recv_ts*/, std::uint32_t /*conn*/,
                        std::span<const char> /*frame*/) {}
};

class Gateway {
public:
    virtual ~Gateway() = default;
    virtual core::Venue venue() const = 0;
    // sink 要活到 stop 返回之后。
    virtual void start(EventSink& sink) = 0;
    // 停掉 io 线程再返回。可以重复调。
    virtual void stop() = 0;
    virtual void send(const core::GatewayCmd& cmd) = 0;
};

} // namespace quant::venues

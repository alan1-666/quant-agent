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
//   Snapshot 的编号（order.cl_id）原样填进 snapshot_id；主动推送的账户更新不能当快照发。
//   CancelAll 没成功就重试，或者报
//   Unavailable，不能悄悄丢掉：恢复流程只能靠「没有动静」判断撤完了。 只是慢、没有失败时不要报
//   Unavailable，把快照压到撤完再回；报了 core 会从撤单重来， 品种一多就永远做不完。
//   还没连上时先报场所 Unavailable（instrument_id = 0），通了再报 Ok。
//   单个品种报过 Stale 或 Unavailable，要由这个品种自己报 Ok；场所级的 Ok 不清它。
//   价格跑出保护价、单子本身没有错的，报 Canceled，不报 Rejected：core
//   对被拒的单马上重试，连着多了会熔断。
//   查一张已经结束的单，要补发还没发过的成交和最终状态，否则它一直是 Unknown。
//   账户是单向持仓，快照里同一品种只能有一条。
//   order.reduce_only 为真的单，必须带上交易所的只减仓标记。
//   凭证只在构造时传入，不出现在日志、异常信息和回报里。

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"

namespace quant::venues {

// 各家共用的行情配置。每家自己的配置结构体里放一份，外加地址和账户凭证。
struct MarketConfig {
    std::vector<core::Instrument> instruments; // 只含这个场所的
    // 1 分钟线从这个开盘时间开始给（整分钟，UTC 纳秒）：
    // 先用 REST 补到现在（backfill = 1），再接实时的。策略预热要的历史就是这样来的。
    // 永续在第一根线之前，先把这段时间结算过的资金费率按时间发完（settled = 2），
    // 从第一根线那时有效的那一次开始。取不到就一直重试，线也不给：策略会把没有费率当成 0。
    std::int64_t bars_from_ns{};
    bool raw = false; // 要不要把原始帧交给 on_raw
};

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
    // 可以在别的线程调。账户没配在这个网关里，抛 std::invalid_argument。
    virtual void send(const core::GatewayCmd& cmd) = 0;
    // 把一个函数投递到 io 线程上跑，可以在别的线程调。
    // 模拟盘的撮合就包在网关外面，靠它和行情同线程。stop 之后投递的直接丢掉。
    virtual void post(std::function<void()> fn) = 0;
    // io 线程最近一次活动的单调时钟时间。
    // io 线程空闲时也至少每秒更新一次，看门狗靠它判断有没有卡死。
    virtual std::int64_t heartbeat_ns() const = 0;
    // 追加 Prometheus 文本：重连次数、限频等待、解析和签名耗时、下单往返等。可以在别的线程调。
    // 指标名以 quant_gateway_ 开头，都带 venue 标签；同名指标的 # TYPE 行只写一次。
    virtual void write_metrics(std::string& out) const = 0;
};

} // namespace quant::venues

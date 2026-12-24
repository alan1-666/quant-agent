#pragma once

// 假网关：一段编出来的行情，加上一个只会记账的「交易所」。端到端测试和本机试跑用，不碰网络。
//
// 价格是时间的函数，同一个品种、同一分钟，不管什么时候问、问几次都一样。
// 所以重启之后补的历史线和重启之前看到的对得上，测试也能拿同一段行情去跑回测。

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include "common.hpp"
#include "quant/venues/gateway.hpp"
#include "quant/venues/post.hpp"

namespace quant::trader {

class FakeGateway final : public venues::Gateway {
public:
    struct Options {
        std::int64_t poll_ns = 200'000'000; // 每隔多久看一次时钟、发一次盘口（真实时间）
        std::set<std::uint32_t> accounts;   // 当成实盘账户收命令的
        Clock clock;
    };
    FakeGateway(core::Venue venue, venues::MarketConfig market, Options options);
    ~FakeGateway() override;

    core::Venue venue() const override { return venue_; }
    void start(venues::EventSink& sink) override;
    void stop() override;
    void send(const core::GatewayCmd& cmd) override;
    void post(std::function<void()> fn) override;
    std::int64_t heartbeat_ns() const override { return heartbeat_.load(); }
    void write_metrics(std::string& out) const override;

    // ---- 测试用 ----
    void set_down(bool down) { down_ = down; }
    void set_stuck(bool stuck) { stuck_ = stuck; } // 心跳不动，像是卡死了
    // 下面三个 start 之前调。
    // 这些分钟没有线（open_time_ns）。
    void drop_bar(std::uint32_t id, std::int64_t open_time) { dropped_.insert({id, open_time}); }
    void delay_backfill(std::uint32_t id, std::int64_t ns) { backfill_delay_[id] = ns; }
    void delay_settlement(std::int64_t ns) { settle_delay_ = ns; } // 真交易所要过几秒才查得到
    std::int64_t polled_at() const { return polled_at_.load(); }   // 行情已经发到哪个时刻
    std::vector<core::GatewayCmd> received() const;                // 真的到了「交易所」的命令
    std::size_t open_orders() const;                               // 还挂着几张

    // 一分钟里开盘在 price(t)、收盘在 price(t + 1 分钟)。
    static std::int64_t price(const core::Instrument& i, std::int64_t t);
    static core::Kline bar(const core::Instrument& i, std::int64_t open_time);
    // 每 8 小时结算一次，每次的费率都不一样，用错了哪一次看得出来
    static constexpr std::int64_t kFundingEvery = 8 * kHourNs;
    static std::int64_t rate(std::int64_t settled_at) {
        return 10'000 + settled_at / kFundingEvery % 7 * 1'000; // 0.010% 到 0.016%
    }

private:
    void loop();
    void poll();
    void send_past_funding(std::int64_t now);
    void send_bars(std::int64_t now);
    void handle(const core::GatewayCmd& cmd);

    core::Venue venue_;
    venues::MarketConfig market_;
    Options options_;
    venues::Poster poster_;
    boost::asio::io_context io_;
    boost::asio::steady_timer timer_;
    std::thread thread_;
    venues::EventSink* sink_ = nullptr;
    std::set<std::pair<std::uint32_t, std::int64_t>> dropped_;
    std::map<std::uint32_t, std::int64_t> next_bar_, backfill_delay_;
    std::int64_t next_funding_ = 0, next_settle_ = 0, settle_delay_ = 0;
    std::int64_t up_since_ = 0;                      // 最近一次连上的时刻
    std::map<std::uint64_t, core::GatewayCmd> open_; // 挂着的单
    std::optional<bool> was_down_;
    std::atomic<bool> down_{false}, stuck_{false}, stopped_{false};
    std::atomic<std::int64_t> heartbeat_{0}, polled_at_{0};
    std::atomic<std::uint64_t> commands_{0};
    mutable std::mutex m_;
    std::vector<core::GatewayCmd> received_;
};

} // namespace quant::trader

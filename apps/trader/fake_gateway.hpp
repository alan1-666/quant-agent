#pragma once

// 假网关：一段编出来的行情，加上一个只会记账的「交易所」。端到端测试和本机试跑用，不碰网络。
//
// 价格是时间的函数，同一个品种、同一分钟，不管什么时候问、问几次都一样。
// 所以重启之后补的历史线和重启之前看到的对得上，测试也能拿同一段行情去跑回测。

#include <atomic>
#include <cstdint>
#include <functional>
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
    // 这些分钟没有线（open_time_ns）。start 之前调。
    void drop_bar(std::uint32_t id, std::int64_t open_time) { dropped_.insert({id, open_time}); }
    std::int64_t polled_at() const { return polled_at_.load(); } // 行情已经发到哪个时刻
    std::vector<core::GatewayCmd> received() const;              // 真的到了「交易所」的命令

    // 一分钟里开盘在 price(t)、收盘在 price(t + 1 分钟)。
    static std::int64_t price(const core::Instrument& i, std::int64_t t);
    static core::Kline bar(const core::Instrument& i, std::int64_t open_time);
    static constexpr std::int64_t kFundingEvery = 8 * kHourNs, kRate = 10'000; // 每 8 小时 0.01%

private:
    void loop();
    void poll();
    void handle(const core::GatewayCmd& cmd);

    core::Venue venue_;
    venues::MarketConfig market_;
    Options options_;
    boost::asio::io_context io_;
    boost::asio::steady_timer timer_;
    std::thread thread_;
    venues::EventSink* sink_ = nullptr;
    std::set<std::pair<std::uint32_t, std::int64_t>> dropped_;
    std::int64_t next_bar_ = 0, next_funding_ = 0;
    std::optional<bool> was_down_;
    std::atomic<bool> down_{false}, stopped_{false};
    std::atomic<std::int64_t> heartbeat_{0}, polled_at_{0};
    std::atomic<std::uint64_t> commands_{0};
    mutable std::mutex m_;
    std::vector<core::GatewayCmd> received_;
};

} // namespace quant::trader

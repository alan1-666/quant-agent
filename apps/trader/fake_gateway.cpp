#include "fake_gateway.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string_view>
#include <utility>

#include <boost/asio/post.hpp>

#include "quant/core/clock.hpp"

namespace quant::trader {

using namespace core;
namespace asio = boost::asio;

std::int64_t FakeGateway::price(const Instrument& i, std::int64_t t) {
    // 几个周期不同的正弦叠起来：有趋势、有波动，处处连续。不同品种错开相位
    const double hours = static_cast<double>(t / 1'000'000'000 % (366 * 86'400)) / 3600.0 +
                         static_cast<double>(i.id) * 17.0;
    const double base = 50'000.0 / static_cast<double>(i.id);
    const double p = base * (1.0 + 0.06 * std::sin(hours / 40.0) + 0.02 * std::sin(hours / 5.0) +
                             0.004 * std::sin(hours * 3.0));
    return floor_to_step(static_cast<std::int64_t>(p * static_cast<double>(pow10(i.price_exp))),
                         i.tick);
}

Kline FakeGateway::bar(const Instrument& i, std::int64_t open_time) {
    Kline k;
    k.exch_ts = open_time + kMinuteNs;
    k.open_time_ns = open_time;
    k.instrument_id = i.id;
    k.open = price(i, open_time);
    k.close = price(i, open_time + kMinuteNs);
    k.high = std::max(k.open, k.close) + 5 * i.tick;
    k.low = std::min(k.open, k.close) - 5 * i.tick;
    k.volume = 1'000 * i.lot;
    if (i.kind == Kind::Spot) {
        k.liquidity = 1e18;
        k.gas_price_wei = 10'000'000;
    }
    return k;
}

FakeGateway::FakeGateway(Venue venue, venues::MarketConfig market, Options options)
    : venue_(venue), market_(std::move(market)), options_(std::move(options)), io_(1), timer_(io_) {
}

FakeGateway::~FakeGateway() {
    FakeGateway::stop();
}

void FakeGateway::start(venues::EventSink& sink) {
    sink_ = &sink;
    next_bar_ = market_.bars_from_ns;
    next_funding_ = (options_.clock() / kFundingEvery + 1) * kFundingEvery;
    heartbeat_ = mono_now_ns();
    thread_ = std::thread([this] {
        loop();
        io_.run();
    });
}

void FakeGateway::stop() {
    if (stopped_.exchange(true))
        return;
    asio::post(io_, [this] { timer_.cancel(); });
    if (thread_.joinable())
        thread_.join();
}

void FakeGateway::loop() {
    if (stopped_)
        return;
    poll();
    timer_.expires_after(std::chrono::nanoseconds(options_.poll_ns));
    timer_.async_wait([this](boost::system::error_code) { loop(); });
}

void FakeGateway::poll() {
    heartbeat_ = mono_now_ns();
    const std::int64_t now = options_.clock();
    if (now == polled_at_)
        return;
    if (const bool down = down_; was_down_ != down) {
        was_down_ = down;
        if (!down) // 先补线再报恢复，和真网关一样
            for (; next_bar_ + kMinuteNs <= now; next_bar_ += kMinuteNs)
                for (const auto& i : market_.instruments) {
                    if (dropped_.contains({i.id, next_bar_}))
                        continue;
                    Kline k = bar(i, next_bar_);
                    k.recv_ts = now;
                    k.backfill = 1;
                    sink_->on_event(k);
                }
        sink_->on_event(
            MdStatus{.recv_ts = now,
                     .venue = venue_,
                     .state = down ? MdStatus::State::Unavailable : MdStatus::State::Ok});
    }
    if (!*was_down_) {
        for (const auto& i : market_.instruments) {
            const std::int64_t p = price(i, now);
            if (market_.raw) {
                const std::string frame =
                    "{\"id\":" + std::to_string(i.id) + ",\"p\":" + std::to_string(p) + "}";
                sink_->on_raw(now, 1, frame);
            }
            sink_->on_event(Bbo{.exch_ts = now,
                                .recv_ts = now,
                                .instrument_id = i.id,
                                .bid = p,
                                .bid_qty = 1'000 * i.lot,
                                .ask = p + i.tick,
                                .ask_qty = 1'000 * i.lot});
            if (i.kind == Kind::Perp)
                sink_->on_event(Funding{.exch_ts = now,
                                        .recv_ts = now,
                                        .instrument_id = i.id,
                                        .mark = p,
                                        .index = p,
                                        .rate = kRate,
                                        .next_ns = next_funding_});
        }
        for (; next_funding_ <= now; next_funding_ += kFundingEvery)
            for (const auto& i : market_.instruments)
                if (i.kind == Kind::Perp)
                    sink_->on_event(Funding{.exch_ts = next_funding_,
                                            .recv_ts = now,
                                            .instrument_id = i.id,
                                            .settled = 1,
                                            .mark = price(i, next_funding_),
                                            .rate = kRate,
                                            .next_ns = next_funding_});
        for (; next_bar_ + kMinuteNs <= now; next_bar_ += kMinuteNs)
            for (const auto& i : market_.instruments) {
                if (dropped_.contains({i.id, next_bar_}))
                    continue;
                Kline k = bar(i, next_bar_);
                k.recv_ts = now;
                sink_->on_event(k);
            }
    }
    polled_at_ = now;
}

void FakeGateway::send(const GatewayCmd& cmd) {
    if (!options_.accounts.contains(cmd.account_id))
        throw std::invalid_argument("假网关没有账户 " + std::to_string(cmd.account_id));
    post([this, cmd] { handle(cmd); });
}

void FakeGateway::post(std::function<void()> fn) {
    asio::post(io_, [this, fn = std::move(fn)] {
        if (!stopped_)
            fn();
    });
}

// 只收单，从不成交。够测「命令有没有到交易所」。
void FakeGateway::handle(const GatewayCmd& cmd) {
    ++commands_;
    {
        std::lock_guard lock(m_);
        received_.push_back(cmd);
    }
    if (down_)
        return; // 断线时命令会丢，回报也没有
    const std::int64_t now = options_.clock();
    if (cmd.kind == GatewayCmd::Kind::Snapshot) {
        sink_->on_event(AccountState{.recv_ts = now,
                                     .snapshot_id = static_cast<std::int64_t>(cmd.order.cl_id),
                                     .account_id = cmd.account_id,
                                     .wallet = 10'000 * kMoneyOne,
                                     .equity = 10'000 * kMoneyOne});
    } else if (cmd.kind == GatewayCmd::Kind::New || cmd.kind == GatewayCmd::Kind::Cancel) {
        Exec e{.recv_ts = now, .account_id = cmd.account_id, .report = {}};
        e.report.ts_ns = now;
        e.report.cl_id = cmd.order.cl_id;
        e.report.instrument_id = cmd.order.instrument_id;
        e.report.side = cmd.order.side;
        e.report.status =
            cmd.kind == GatewayCmd::Kind::New ? OrderStatus::New : OrderStatus::Canceled;
        sink_->on_event(e);
    }
}

std::vector<GatewayCmd> FakeGateway::received() const {
    std::lock_guard lock(m_);
    return received_;
}

void FakeGateway::write_metrics(std::string& out) const {
    out += "# TYPE quant_gateway_commands_total counter\nquant_gateway_commands_total{venue=\"" +
           std::string(to_string(venue_)) + "\"} " + std::to_string(commands_.load()) + "\n";
}

} // namespace quant::trader

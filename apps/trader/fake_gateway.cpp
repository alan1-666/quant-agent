#include "fake_gateway.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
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
    for (const auto& i : market_.instruments)
        next_bar_[i.id] = market_.bars_from_ns;
    next_funding_ = next_settle_ = (options_.clock() / kFundingEvery + 1) * kFundingEvery;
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

// 发到 now 为止的线。连上之前就收盘的算补的。
void FakeGateway::send_bars(std::int64_t now) {
    for (const auto& i : market_.instruments) {
        if (auto late = backfill_delay_.find(i.id);
            late != backfill_delay_.end() && now < up_since_ + late->second)
            continue;
        for (std::int64_t& next = next_bar_[i.id]; next + kMinuteNs <= now; next += kMinuteNs) {
            if (dropped_.contains({i.id, next}))
                continue;
            Kline k = bar(i, next);
            k.recv_ts = now;
            k.backfill = next + kMinuteNs <= up_since_ ? 1 : 0;
            sink_->on_event(k);
        }
    }
}

// 第一次连上：补线之前，先从旧到新发一遍那段时间里已经结算过的费率。没有结算价，只给策略预热用。
void FakeGateway::send_past_funding(std::int64_t now) {
    for (const auto& i : market_.instruments)
        for (std::int64_t t = (market_.bars_from_ns / kFundingEvery + 1) * kFundingEvery;
             i.kind == Kind::Perp && t <= now; t += kFundingEvery)
            sink_->on_event(Funding{.exch_ts = t,
                                    .recv_ts = now,
                                    .instrument_id = i.id,
                                    .settled = 2,
                                    .rate = rate(t),
                                    .next_ns = t});
}

void FakeGateway::poll() {
    if (!stuck_)
        heartbeat_ = mono_now_ns();
    const std::int64_t now = options_.clock();
    if (now == polled_at_)
        return;
    if (const bool down = down_; was_down_ != down) {
        was_down_ = down;
        if (!down) { // 先补线再报恢复，和真网关一样
            if (up_since_ == 0)
                send_past_funding(now);
            up_since_ = now;
            send_bars(now);
        }
        sink_->on_event(
            MdStatus{.recv_ts = now,
                     .venue = venue_,
                     .state = down ? MdStatus::State::Unavailable : MdStatus::State::Ok});
    }
    if (!*was_down_) {
        // 一到点，预测值就是再下一次的了；这一次的结果要过一会儿才有
        while (next_funding_ <= now)
            next_funding_ += kFundingEvery;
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
                                        .rate = rate(next_funding_),
                                        .next_ns = next_funding_});
        }
        for (; next_settle_ + settle_delay_ <= now; next_settle_ += kFundingEvery)
            for (const auto& i : market_.instruments)
                if (i.kind == Kind::Perp)
                    sink_->on_event(Funding{.exch_ts = next_settle_,
                                            .recv_ts = now,
                                            .instrument_id = i.id,
                                            .settled = 1,
                                            .mark = price(i, next_settle_),
                                            .rate = rate(next_settle_),
                                            .next_ns = next_settle_});
        send_bars(now);
    }
    polled_at_ = now;
}

void FakeGateway::send(const GatewayCmd& cmd) {
    if (!options_.accounts.contains(cmd.account_id))
        throw std::invalid_argument("假网关没有账户 " + std::to_string(cmd.account_id));
    poster_(io_, [this, cmd] {
        if (!stopped_)
            handle(cmd);
    });
}

void FakeGateway::post(std::function<void()> fn) {
    poster_(io_, [this, fn = std::move(fn)] {
        if (!stopped_)
            fn();
    });
}

// 只收单，从不成交。够测「命令有没有到交易所」。吃单不成交就立刻结束，不留在场上，和真的一样。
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
        return;
    }
    auto report = [&](const OrderRequest& o, OrderStatus status) {
        Exec e{.recv_ts = now, .account_id = cmd.account_id, .report = {}};
        e.report.ts_ns = now;
        e.report.cl_id = o.cl_id;
        e.report.instrument_id = o.instrument_id;
        e.report.side = o.side;
        e.report.status = status;
        sink_->on_event(e);
    };
    std::lock_guard lock(m_);
    if (cmd.kind == GatewayCmd::Kind::New) {
        report(cmd.order, OrderStatus::New);
        if (cmd.order.kind == OrderKind::Ioc)
            report(cmd.order, OrderStatus::Canceled);
        else
            open_[cmd.order.cl_id] = cmd;
    } else if (cmd.kind == GatewayCmd::Kind::Cancel) {
        open_.erase(cmd.order.cl_id);
        report(cmd.order, OrderStatus::Canceled);
    } else if (cmd.kind == GatewayCmd::Kind::Query) {
        if (open_.contains(cmd.order.cl_id))
            report(cmd.order, OrderStatus::New);
        else
            sink_->on_event(NotFound{.recv_ts = now,
                                     .cl_id = cmd.order.cl_id,
                                     .account_id = cmd.account_id,
                                     .instrument_id = cmd.order.instrument_id});
    } else if (cmd.kind == GatewayCmd::Kind::CancelAll) {
        std::erase_if(open_, [&](const auto& o) {
            if (o.second.account_id != cmd.account_id)
                return false;
            report(o.second.order, OrderStatus::Canceled);
            return true;
        });
    }
}

std::vector<GatewayCmd> FakeGateway::received() const {
    std::lock_guard lock(m_);
    return received_;
}

std::size_t FakeGateway::open_orders() const {
    std::lock_guard lock(m_);
    return open_.size();
}

void FakeGateway::write_metrics(std::string& out) const {
    out += "# TYPE quant_gateway_commands_total counter\nquant_gateway_commands_total{venue=\"" +
           std::string(to_string(venue_)) + "\"} " + std::to_string(commands_.load()) + "\n";
}

} // namespace quant::trader

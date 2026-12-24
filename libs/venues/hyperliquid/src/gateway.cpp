#include "quant/venues/hyperliquid/gateway.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include "account.hpp"
#include "context.hpp"
#include "market.hpp"
#include "quant/core/clock.hpp"
#include "quant/venues/post.hpp"

namespace quant::venues::hyperliquid {

namespace asio = boost::asio;

namespace {

constexpr std::int64_t kMaxBars = 5'000; // 交易所只留这么多，含还没收盘的那根

[[noreturn]] void bad(const std::string& what) {
    throw std::invalid_argument("Hyperliquid 网关的配置不对：" + what);
}

Config checked(Config c) {
    if (c.market.instruments.empty())
        bad("没有品种");
    std::set<std::uint32_t> ids;
    std::set<std::string> symbols;
    for (const auto& i : c.market.instruments) {
        core::validate(i);
        if (i.venue != "hyperliquid" || i.kind != core::Kind::Perp)
            bad(i.symbol + " 不是 Hyperliquid 的永续");
        if (i.price_exp + i.qty_exp != kPerpPriceDecimals)
            bad(i.symbol + " 的价格小数位应当是 6 减去数量小数位");
        if (i.id == 0 || i.id >= 0x80000000u || !ids.insert(i.id).second ||
            !symbols.insert(i.symbol).second)
            bad(i.symbol + " 的编号不能用，或者重复了");
    }
    const std::int64_t minute = core::utc_now_ns() / md::kMinuteNs;
    if (c.market.bars_from_ns <= 0 || c.market.bars_from_ns % md::kMinuteNs != 0 ||
        c.market.bars_from_ns / md::kMinuteNs > minute)
        bad("K 线的起点要是过去的整分钟");
    const std::int64_t missing = minute - (kMaxBars - 1) - c.market.bars_from_ns / md::kMinuteNs;
    if (missing > 0)
        bad("K 线的起点太早，交易所只留最近 5000 根，会缺 " + std::to_string(missing) + " 根");

    validate(c.client);
    if (c.weight_per_minute < Throttle::kMinWeight || c.weight_per_minute > Throttle::kMaxWeight)
        bad("每分钟的权重要在 250 到 1200 之间");
    if (c.accounts.size() > 9)
        bad("账户太多：每个账户要一条连接，官方一个 IP 最多 10 条");
    std::set<std::uint32_t> account_ids;
    std::set<evm::Address> keys, users;
    for (const auto& a : c.accounts) {
        const std::string name = "账户 " + std::to_string(a.account_id);
        if (!account_ids.insert(a.account_id).second || !users.insert(a.query_address()).second)
            bad(name + " 重复了");
        // 编号（nonce）按签名的钱包算，两个账户共用一个会互相挤掉
        if (!keys.insert(a.api_key.address()).second)
            bad(name + " 和别的账户用了同一个 API 钱包");
        if (a.api_key.address() == a.master)
            bad(name + " 给的是主钱包的私钥，应当用 API 钱包的");
        if (a.leverage < 1)
            bad(name + " 没有写杠杆倍数");
    }
    if (!c.log)
        c.log = [](std::string_view s) {
            std::fprintf(stderr, "%.*s\n", static_cast<int>(s.size()), s.data());
        };
    return c;
}

class Impl final : public Gateway {
public:
    explicit Impl(Config config)
        : config_(checked(std::move(config))), tls_(net::make_tls_context()),
          ctx_{.io = io_,
               .tls = tls_,
               .config = config_,
               .metrics = metrics_,
               .throttle = Throttle(io_, config_.weight_per_minute, &metrics_.throttle_wait)},
          timer_(io_) {
        heartbeat_ = core::mono_now_ns();
    }
    ~Impl() override { stop(); }

    core::Venue venue() const override { return core::Venue::Hyperliquid; }

    void start(EventSink& sink) override {
        if (ctx_.sink)
            throw std::logic_error("网关只能启动一次");
        ctx_.sink = &sink;
        thread_ = std::thread([this] {
            market_.emplace(ctx_);
            for (const auto& a : config_.accounts)
                links_.push_back(std::make_unique<AccountLink>(ctx_, a));
            ctx_.changed = [this] { update(); };
            update();
            tick();
            const auto guard = asio::make_work_guard(io_);
            // 下游抛出来的异常不接：那是程序错误，让进程停下
            io_.run();
        });
    }

    void stop() override {
        if (!thread_.joinable())
            return;
        asio::post(io_, [this] {
            // 收掉各个客户端，它们之后都不再回调。正在解析域名的不能中断，所以不等它，直接停
            for (auto& l : links_)
                l->stop();
            market_->stop();
            io_.stop();
        });
        thread_.join();
    }

    void send(const core::GatewayCmd& cmd) override {
        for (std::size_t i = 0; i < config_.accounts.size(); ++i)
            if (config_.accounts[i].account_id == cmd.account_id)
                return poster_(io_, [this, i, cmd] { links_[i]->handle(cmd); });
        throw std::invalid_argument("Hyperliquid 网关里没有账户 " + std::to_string(cmd.account_id));
    }
    void post(std::function<void()> fn) override { poster_(io_, std::move(fn)); }
    std::int64_t heartbeat_ns() const override { return heartbeat_; }
    void write_metrics(std::string& out) const override;

private:
    void update() {
        bool ready = true;
        for (const auto& l : links_)
            ready = ready && l->ready();
        market_->update_venue(ready);
    }
    void tick() {
        const std::int64_t now = core::mono_now_ns();
        heartbeat_ = now;
        market_->tick(now);
        for (auto& l : links_)
            l->tick(now);
        timer_.expires_after(std::chrono::milliseconds(100));
        timer_.async_wait([this](const boost::system::error_code& ec) {
            if (!ec)
                tick();
        });
    }

    const Config config_;
    Metrics metrics_;
    Poster poster_;
    asio::io_context io_{1};
    asio::ssl::context tls_;
    Context ctx_;
    asio::steady_timer timer_;
    std::optional<Market> market_;
    std::vector<std::unique_ptr<AccountLink>> links_;
    std::atomic<std::int64_t> heartbeat_{0};
    std::thread thread_;
};

void Impl::write_metrics(std::string& out) const {
    const std::string tag = "venue=\"hyperliquid\"";
    auto type = [&](const char* name, const char* kind) {
        out += "# TYPE quant_gateway_" + std::string(name) + " " + kind + "\n";
    };
    auto value = [&](const char* name, const std::string& labels, auto v) {
        out += "quant_gateway_" + std::string(name) + "{" + tag + labels + "} " +
               std::to_string(v) + "\n";
    };
    auto histogram = [&](const char* name, const core::Histogram& h) {
        type(name, "histogram");
        h.write_prometheus(out, "quant_gateway_" + std::string(name), tag);
    };
    type("reconnects_total", "counter");
    value("reconnects_total", ",stream=\"market\"", metrics_.market_reconnects.load());
    value("reconnects_total", ",stream=\"private\"", metrics_.private_reconnects.load());
    type("rate_limited_total", "counter");
    value("rate_limited_total", "", ctx_.throttle.limited());
    type("parse_errors_total", "counter");
    value("parse_errors_total", "", metrics_.parse_errors.load());
    type("bar_conflicts_total", "counter");
    value("bar_conflicts_total", "", metrics_.bar_conflicts.load());
    type("accounts_refused", "gauge");
    value("accounts_refused", "", metrics_.accounts_refused.load());
    type("accounts_without_dead_man", "gauge");
    value("accounts_without_dead_man", "", metrics_.without_dead_man.load());
    histogram("throttle_wait_seconds", metrics_.throttle_wait);
    histogram("parse_seconds", metrics_.parse);
    histogram("command_to_wire_seconds", metrics_.client.sign);
    histogram("order_round_trip_seconds", metrics_.client.round_trip);
}

} // namespace

std::unique_ptr<venues::Gateway> make_gateway(Config config) {
    return std::make_unique<Impl>(std::move(config));
}

} // namespace quant::venues::hyperliquid

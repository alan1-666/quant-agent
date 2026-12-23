// Hyperliquid 永续。

#include "venue.hpp"

#include <functional>
#include <stdexcept>
#include <string_view>

#include "quant/venues/hyperliquid/client.hpp"

namespace quant::guard {

namespace hl = venues::hyperliquid;

namespace {

// text 里有几处 part。
std::size_t count(std::string_view text, std::string_view part) {
    std::size_t n = 0;
    for (std::size_t at = 0; (at = text.find(part, at)) != text.npos; at += part.size())
        ++n;
    return n;
}

class Hyperliquid final : public Venue {
public:
    Hyperliquid(asio::io_context& io, asio::ssl::context& tls, hl::Config config,
                std::set<std::string> symbols, std::shared_ptr<hl::Throttle> throttle,
                std::chrono::nanoseconds list_every)
        : io_(io), tls_(tls), symbols_(std::move(symbols)), config_(config.client),
          account_(std::move(config.accounts.at(0))), throttle_(std::move(throttle)),
          list_every_(list_every.count()), client_(connect()) {}

    asio::awaitable<View> look() override {
        const hl::AccountSnapshot s = need(co_await wait_for<hl::Result<hl::AccountSnapshot>>(
                                               [&](auto cb) { client_->account(std::move(cb)); }),
                                           "查账户");
        View v{.time_ns = s.time_ms * 1'000'000, .equity = s.equity, .positions = {}};
        for (const hl::Position& p : s.positions) {
            const auto coin = client_->universe().find(p.coin);
            if (p.qty == 0 || coin == client_->universe().end()) {
                // 刚上架，品种表里还没有：数量和市值都不知道。它不在白名单里，照样会触发，
                // 平仓时客户端会重拉一次品种表
                v.positions.push_back({.symbol = p.coin, .qty = "", .notional = 0});
                continue;
            }
            const int qty_exp = coin->second.sz_decimals;
            const core::Money cost =
                core::notional(p.entry_price, hl::kPerpPriceDecimals - qty_exp, p.qty, qty_exp);
            const core::Money value = cost + p.unrealized; // 空头两项都是反的，绝对值一样对
            v.positions.push_back({.symbol = p.coin,
                                   .qty = core::format_fixed(p.qty, qty_exp),
                                   .notional = value < 0 ? -value : value});
        }
        co_return v;
    }

    asio::awaitable<void> cancel_all(bool settled) override {
        if (settled && core::mono_now_ns() < listed_ + list_every_)
            co_return;
        need(co_await breakable<hl::Nothing>([&](auto cb) { client_->cancel_all(std::move(cb)); }),
             "全撤");
        listed_ = core::mono_now_ns();
    }

    asio::awaitable<Flattened> flatten(std::int64_t band) override {
        const auto r = co_await breakable<std::size_t>([&](auto cb) {
            client_->flatten(std::max<std::int64_t>(band / 10'000, 1), std::move(cb));
        });
        // 客户端没有说哪张单是「不知道执行没有」，单子也没有编号可查，所以只要有一个没成，
        // 就都按不知道算。单子带 5 秒有效期，等它过了再返回：那时它要么已经成交，
        // 要么永远不会成交。
        // ponytail: 明确被拒的也多等了 6 秒。要快就让客户端把「不知道」单独报出来
        if (!r.ok() || !r.error.empty())
            co_await sleep_for(std::chrono::seconds(6));
        // 对手单不够有两种样子：一点没成交，交易所有固定的说法；成交了一部分，客户端不报错，
        // 但是还剩着。没下成单的品种它会写一句「X 没平：…」，剩下的比这个多，就是有成交了一部分的
        co_return Flattened{.why = r.error,
                            .thin = r.error.find("could not immediately match") != r.error.npos ||
                                    (r.ok() && r.value > count(r.error, " 没平："))};
    }

    // 客户端的撤单、平仓是自己一步接一步往下走的，要它停下来，只能整个换掉。
    void halt() override {
        if (!give_up_)
            return;
        client_ = connect();
        give_up_();
    }

    asio::awaitable<void> check() override {
        // 不核对杠杆，所以品种给空的。API 钱包会过期、会被顶掉，这里能发现
        checking_ = connect();
        need(co_await wait_for<hl::Result<hl::Nothing>>(
                 [&](auto cb) { checking_->verify({}, std::move(cb)); }),
             "核对账户");
        for (const std::string& s : symbols_)
            if (!checking_->universe().contains(s))
                throw std::runtime_error("白名单里的 " + s + " 不在 Hyperliquid 的品种表里");
    }

private:
    template <class T> static T need(hl::Result<T> r, const char* what) {
        if (!r.ok())
            throw std::runtime_error(std::string(what) + "没成功：" + r.error);
        return std::move(r.value);
    }

    std::unique_ptr<hl::Client> connect() const {
        return std::make_unique<hl::Client>(io_, tls_, config_, *throttle_, &account_);
    }

    // 等的时候 halt 可以叫停。
    template <class T, class Start> asio::awaitable<hl::Result<T>> breakable(Start start) {
        auto r = co_await wait_for<hl::Result<T>>([&](auto cb) {
            give_up_ = [cb] { cb({hl::Status::Unknown, {}, "已经解锁，不做了"}); };
            start(cb);
        });
        give_up_ = nullptr;
        co_return r;
    }

    asio::io_context& io_;
    asio::ssl::context& tls_;
    std::set<std::string> symbols_;
    hl::ClientConfig config_;
    hl::Account account_;
    std::shared_ptr<hl::Throttle> throttle_;
    std::int64_t list_every_;
    std::unique_ptr<hl::Client> client_, checking_; // 核对用它自己的
    std::function<void()> give_up_;                 // 正在撤单或者平仓时才有
    std::int64_t listed_ = 0;                       // 上次确认没有挂单的时间
};

} // namespace

std::unique_ptr<Venue> make_hyperliquid(asio::io_context& io, asio::ssl::context& tls,
                                        hl::Config config, std::set<std::string> symbols,
                                        std::shared_ptr<hl::Throttle> throttle,
                                        std::chrono::nanoseconds list_every) {
    return std::make_unique<Hyperliquid>(io, tls, std::move(config), std::move(symbols),
                                         std::move(throttle), list_every);
}

} // namespace quant::guard

// Hyperliquid 永续。

#include "venue.hpp"

#include <stdexcept>

#include "quant/venues/hyperliquid/client.hpp"

namespace quant::guard {

namespace hl = venues::hyperliquid;

namespace {

class Hyperliquid final : public Venue {
public:
    Hyperliquid(asio::io_context& io, asio::ssl::context& tls, hl::Config config,
                std::set<std::string> symbols, std::shared_ptr<hl::Throttle> throttle)
        : symbols_(std::move(symbols)), account_(std::move(config.accounts.at(0))),
          throttle_(std::move(throttle)), client_(io, tls, config.client, *throttle_, &account_) {}
    ~Hyperliquid() override { client_.stop(); }

    asio::awaitable<View> look() override {
        const hl::AccountSnapshot s = need(co_await wait_for<hl::Result<hl::AccountSnapshot>>(
                                               [&](auto cb) { client_.account(std::move(cb)); }),
                                           "查账户");
        View v{.time_ns = s.time_ms * 1'000'000, .equity = s.equity, .positions = {}};
        for (const hl::Position& p : s.positions) {
            const auto coin = client_.universe().find(p.coin);
            if (p.qty == 0 || coin == client_.universe().end()) {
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

    asio::awaitable<void> cancel_all() override {
        need(co_await wait_for<hl::Result<hl::Nothing>>(
                 [&](auto cb) { client_.cancel_all(std::move(cb)); }),
             "全撤");
    }

    asio::awaitable<std::string> flatten(std::int64_t band) override {
        const auto r = co_await wait_for<hl::Result<std::size_t>>([&](auto cb) {
            client_.flatten(std::max<std::int64_t>(band / 10'000, 1), std::move(cb));
        });
        // 客户端没有说哪张单是「不知道执行没有」，单子也没有编号可查，所以只要有一个没成，
        // 就都按不知道算。单子带 5 秒有效期，等它过了再返回：那时它要么已经成交，
        // 要么永远不会成交。
        // ponytail: 明确被拒的也多等了 6 秒。要快就让客户端把「不知道」单独报出来
        if (!r.ok() || !r.error.empty())
            co_await sleep_for(std::chrono::seconds(6));
        co_return r.error;
    }

    asio::awaitable<void> check() override {
        // 不核对杠杆，所以品种给空的。API 钱包会过期、会被顶掉，这里能发现
        need(co_await wait_for<hl::Result<hl::Nothing>>(
                 [&](auto cb) { client_.verify({}, std::move(cb)); }),
             "核对账户");
        for (const std::string& s : symbols_)
            if (!client_.universe().contains(s))
                throw std::runtime_error("白名单里的 " + s + " 不在 Hyperliquid 的品种表里");
    }

private:
    template <class T> static T need(hl::Result<T> r, const char* what) {
        if (!r.ok())
            throw std::runtime_error(std::string(what) + "没成功：" + r.error);
        return std::move(r.value);
    }

    std::set<std::string> symbols_;
    hl::Account account_;
    std::shared_ptr<hl::Throttle> throttle_;
    hl::Client client_;
};

} // namespace

std::unique_ptr<Venue> make_hyperliquid(asio::io_context& io, asio::ssl::context& tls,
                                        hl::Config config, std::set<std::string> symbols,
                                        std::shared_ptr<hl::Throttle> throttle) {
    return std::make_unique<Hyperliquid>(io, tls, std::move(config), std::move(symbols),
                                         std::move(throttle));
}

} // namespace quant::guard

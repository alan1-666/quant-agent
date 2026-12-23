// Arbitrum 上的 Uniswap v3 现货。「持仓」是钱包里的 WETH，「平仓」是卖成 USDC。

#include "venue.hpp"

#include <variant>

#include "quant/venues/uniswap_v3/client.hpp"

namespace quant::guard {

namespace uni = venues::uniswap_v3;

namespace {

class Uniswap final : public Venue {
public:
    Uniswap(asio::io_context& io, asio::ssl::context& tls, const uni::Config& config)
        : in_(config.market.instruments.at(0)), max_funds_(config.max_funds),
          max_gas_fee_wei_(config.max_gas_fee_wei),
          client_(io, tls, config, config.accounts.at(0).account_id) {}
    ~Uniswap() override { client_.stop(); }

    asio::awaitable<View> look() override {
        if (!resumed_) { // 上次退出时还有一笔在途的，先查清，不然后面的平仓都会被拒
            co_await client_.resume([](const core::Msg&) {});
            resumed_ = true;
        }
        const uni::Wallet w = co_await client_.wallet();
        View v{.time_ns = w.time_s * 1'000'000'000, .equity = w.equity, .positions = {}};
        // 和 Client::flatten 同一个标准：小于一张最小的单就卖不掉，不算持仓
        const std::int64_t qty = core::trunc_to_step(w.position, in_.lot);
        const core::Money value = core::notional(w.price, in_.price_exp, qty, in_.qty_exp);
        if (qty > 0 && value >= in_.min_notional)
            v.positions.push_back({.symbol = in_.symbol,
                                   .qty = core::format_fixed(qty, in_.qty_exp),
                                   .notional = value});
        co_return v;
    }

    // 链上没有挂单。trader 可能有一笔在途：flatten 用同一个 nonce 去抢，两笔只有一笔能上链。
    asio::awaitable<void> cancel_all() override { co_return; }

    asio::awaitable<std::string> flatten(std::int64_t band) override {
        std::string problem = "没有给出结果"; // 回执和订单对不上时客户端不报
        const bool sent = co_await client_.flatten(band, next_order_id(), [&](const core::Msg& m) {
            if (const auto* e = std::get_if<core::Exec>(&m)) {
                if (e->report.status == core::OrderStatus::Filled)
                    problem.clear();
                else if (e->report.status == core::OrderStatus::Canceled)
                    problem = "这一笔没有成交：价格跑出了保护价，或者过期、回滚了";
                else if (e->report.status == core::OrderStatus::Rejected)
                    problem = "这一笔没有发出去，原因见上面客户端的日志";
            } else if (std::holds_alternative<core::NotFound>(m)) {
                problem = "nonce 被这个地址的另一笔交易占了";
            }
        });
        // 返回 false 是没有可卖的，true 只说明试过了
        co_return sent ? problem : "";
    }

    asio::awaitable<void> check() override {
        co_await client_.check_setup();
        const uni::Wallet w = co_await client_.wallet();
        // 平一次最多两笔：授权、卖出。每笔最坏按单笔 gas 费的上限算
        const core::Money gas =
            core::mul_div_round(core::mul_div_round(static_cast<std::int64_t>(max_gas_fee_wei_),
                                                    w.price, 1'000'000'000'000'000'000),
                                2 * core::pow10(core::kMoneyExp - in_.price_exp), 1);
        if (w.gas_balance < gas)
            throw std::runtime_error("付 gas 的 ETH 只值 " +
                                     core::format_fixed(w.gas_balance, core::kMoneyExp) +
                                     " 美元，不够两笔交易");
        if (w.equity + w.gas_balance > max_funds_)
            throw std::runtime_error("地址里的资金超过上限，把多的转走");
    }

private:
    core::Instrument in_;
    core::Money max_funds_;
    std::uint64_t max_gas_fee_wei_;
    uni::Client client_;
    bool resumed_ = false;
};

} // namespace

std::unique_ptr<Venue> make_uniswap(asio::io_context& io, asio::ssl::context& tls,
                                    uni::Config config) {
    return std::make_unique<Uniswap>(io, tls, config);
}

} // namespace quant::guard

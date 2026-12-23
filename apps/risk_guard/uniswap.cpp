// Arbitrum 上的 Uniswap v3 现货。「持仓」是钱包里的 WETH，「平仓」是卖成 USDC。

#include "venue.hpp"

#include <filesystem>
#include <variant>

#include "quant/venues/uniswap_v3/client.hpp"

namespace quant::guard {

namespace uni = venues::uniswap_v3;

namespace {

class Uniswap final : public Venue {
public:
    Uniswap(asio::io_context& io, asio::ssl::context& tls, uni::Config config)
        : io_(io), tls_(tls), config_(std::move(config)), in_(config_.market.instruments.at(0)),
          client_(connect(config_)) {}
    ~Uniswap() override {
        if (client_)
            client_->stop();
    }

    asio::awaitable<View> look() override {
        if (!client_)
            client_ = connect(config_);
        // 流水里有一笔没写上结果的，先查清、补上，不然后面的平仓都会被拒。多半是上次退出时
        // 还在途的，也可能是刚才那笔做完了、结果没写进去（盘满了）。没有就马上返回
        co_await client_->resume([](const core::Msg&) {});
        const uni::Wallet w = co_await client_->wallet();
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
    asio::awaitable<void> cancel_all(bool) override { co_return; }

    asio::awaitable<Flattened> flatten(std::int64_t band) override {
        Flattened out{.why = "没有给出结果"}; // 回执和订单对不上时客户端不报
        bool rejected = false;
        selling_ = next_order_id();
        const bool sent = co_await client_->flatten(band, selling_, [&](const core::Msg& m) {
            if (const auto* e = std::get_if<core::Exec>(&m)) {
                if (e->report.status == core::OrderStatus::Filled) {
                    out.why.clear();
                } else if (e->report.status == core::OrderStatus::Canceled) {
                    out = {.why = "这一笔没有成交：价格跑出了保护价，或者过期、回滚了",
                           .thin = true};
                } else if (e->report.status == core::OrderStatus::Rejected) {
                    out.why = "这一笔没有发出去，原因见上面客户端的日志";
                    rejected = true;
                }
            } else if (std::holds_alternative<core::NotFound>(m)) {
                out.why = "nonce 被这个地址的另一笔交易占了";
            }
        });
        selling_ = 0;
        // 没发出去，原因里有一种是流水文件写坏了，客户端要重新打开它才肯再发。分不出是不是，
        // 重新打开又很便宜，所以都重开
        if (rejected)
            client_.reset();
        // 返回 false 是没有可卖的，true 只说明试过了
        co_return sent ? out : Flattened{};
    }

    // 还没签名的就不发了。
    void halt() override {
        if (selling_ != 0)
            client_->cancel(selling_);
    }

    asio::awaitable<void> check() override {
        // 同一个客户端不能同时做两件事，所以另开一个，流水也另放一个目录。它只查，不发交易
        uni::Config config = config_;
        config.journal_dir += "/check";
        std::filesystem::create_directories(config.journal_dir);
        checking_.reset(); // 先关后开：文件有锁
        checking_ = connect(config);
        co_await checking_->check_setup();
        const uni::Wallet w = co_await checking_->wallet();
        // 平一次最多两笔：授权、卖出。每笔最坏按单笔 gas 费的上限算
        const core::Money gas = core::mul_div_round(
            core::mul_div_round(static_cast<std::int64_t>(config_.max_gas_fee_wei), w.price,
                                1'000'000'000'000'000'000),
            2 * core::pow10(core::kMoneyExp - in_.price_exp), 1);
        if (w.gas_balance < gas)
            throw std::runtime_error("付 gas 的 ETH 只值 " +
                                     core::format_fixed(w.gas_balance, core::kMoneyExp) +
                                     " 美元，不够两笔交易");
        if (w.equity + w.gas_balance > config_.max_funds)
            throw std::runtime_error("地址里的资金超过上限，把多的转走");
    }

private:
    std::unique_ptr<uni::Client> connect(const uni::Config& config) const {
        return std::make_unique<uni::Client>(io_, tls_, config, config.accounts.at(0).account_id);
    }

    asio::io_context& io_;
    asio::ssl::context& tls_;
    uni::Config config_; // 里面有私钥，重开客户端时要用
    core::Instrument in_;
    std::unique_ptr<uni::Client> client_; // 空的：要重新打开
    std::unique_ptr<uni::Client> checking_;
    std::uint64_t selling_ = 0; // 正在卖的那张单
};

} // namespace

std::unique_ptr<Venue> make_uniswap(asio::io_context& io, asio::ssl::context& tls,
                                    uni::Config config) {
    return std::make_unique<Uniswap>(io, tls, std::move(config));
}

} // namespace quant::guard

#include "gateway_factory.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "fake_gateway.hpp"
#include "json_object.hpp"
#include "paper_gateway.hpp"
#include "quant/evm/sign.hpp"
#include "strategies.hpp"

namespace quant::trader {

std::vector<LiveAccount> live_accounts(const Config& config, core::Venue venue) {
    std::vector<LiveAccount> out;
    for (const auto& [id, a] : config.accounts)
        if (a.venue == venue && a.mode == approval::Mode::Live) {
            // 模拟盘留下的策略会被装到真账户上，再因为没有实盘批准而下线：真账户里的单被撤掉、仓被平掉
            if (std::filesystem::exists(PaperGateway::path_of(config.state_dir, id)))
                throw std::invalid_argument("账户 " + std::to_string(id) +
                                            " 跑过模拟盘，实盘要用另一个编号");
            out.push_back({id, a.gateway});
        }
    // 反过来，实盘改成模拟：接管的是一个空的模拟账户，马上就「平完」下线，交易所里的真仓位没人管。
    // 模拟账户一启动就有存盘，所以名单上有它、却没有存盘的，上次就是实盘
    for (const AccountSpec& o : load_orphans(config.state_dir)) {
        const auto a = config.accounts.find(o.account_id);
        if (a != config.accounts.end() && a->second.venue == venue &&
            a->second.mode == approval::Mode::Paper &&
            !std::filesystem::exists(PaperGateway::path_of(config.state_dir, o.account_id)))
            throw std::invalid_argument(
                "账户 " + std::to_string(o.account_id) +
                " 上次是实盘（loaded.json 里有它，却没有模拟盘的存盘），交易所里可能还有仓位。"
                "先改回 live，让策略 " +
                std::to_string(o.strategy_id) + " 平仓下线，模拟盘另用一个编号");
    }
    return out;
}

void check_gateway(const VenueSettings& settings, venues::MarketConfig market,
                   const std::vector<LiveAccount>& live) {
    if (settings.gateway != "uniswap_v3") {
        make_gateway(settings, std::move(market), live, core::utc_now_ns);
        return;
    }
    // Uniswap 的网关一构造就锁住流水文件，会和正在跑的进程抢。所以账户单独查，再造一个不带账户的
    const auto c = app::uniswap_config(settings.options, market, live);
    for (const auto& a : c.accounts)
        try {
            (void)evm::PrivateKey::from_hex(a.private_key);
        } catch (const std::exception& e) {
            app::bad_config("账户 " + std::to_string(a.account_id) + " 的凭证文件", e.what());
        }
    if (!c.accounts.empty()) {
        if (!std::filesystem::is_directory(c.journal_dir))
            app::bad_config("journal_dir", c.journal_dir + " 不是目录，要先建好");
        need_writable_dir(c.journal_dir);
        for (const auto& f : std::filesystem::directory_iterator(c.journal_dir))
            need_writable_file(f.path().string());
    }
    make_gateway(settings, std::move(market), {}, core::utc_now_ns);
}

std::unique_ptr<venues::Gateway> make_gateway(const VenueSettings& settings,
                                              venues::MarketConfig market,
                                              const std::vector<LiveAccount>& live, Clock clock) {
    if (settings.gateway == "fake") {
        FakeGateway::Options o;
        o.clock = std::move(clock);
        o.poll_ns = settings.options.value("poll_ms", std::int64_t{200}) * 1'000'000;
        if (o.poll_ns <= 0)
            throw std::invalid_argument("假网关的 poll_ms 要大于 0");
        for (const auto& a : live)
            o.accounts.insert(a.account_id);
        return std::make_unique<FakeGateway>(settings.venue, std::move(market), std::move(o));
    }
    const std::pair<std::string_view, core::Venue> kReal[] = {
        {"binance", core::Venue::BinanceUm},
        {"hyperliquid", core::Venue::Hyperliquid},
        {"uniswap_v3", core::Venue::UniswapV3Arb}};
    for (const auto& [name, venue] : kReal)
        if (settings.gateway == name && settings.venue != venue)
            throw std::invalid_argument("网关 " + settings.gateway + " 不是给 " +
                                        std::string(core::to_string(settings.venue)) + " 用的");
    if (settings.gateway == "binance")
        return venues::binance::make_gateway(
            app::binance_config(settings.options, std::move(market), live));
    if (settings.gateway == "hyperliquid")
        return venues::hyperliquid::make_gateway(
            app::hyperliquid_config(settings.options, std::move(market), live));
    if (settings.gateway == "uniswap_v3")
        return venues::uniswap_v3::make_gateway(
            app::uniswap_config(settings.options, std::move(market), live));
    throw std::invalid_argument("不认识的网关种类 " + settings.gateway);
}

} // namespace quant::trader

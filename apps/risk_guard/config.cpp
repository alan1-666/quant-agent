#include "config.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "json_object.hpp"
#include "process.hpp"
#include "quant/core/refdata.hpp"
#include "quant/evm/sign.hpp"
#include "venue_config.hpp"

namespace quant::guard {

using app::bad_config;
using app::JsonObject;
using nlohmann::json;

namespace {

json parse_file(const std::string& path) {
    json doc = json::parse(app::read_all(path), nullptr, false);
    if (doc.is_discarded())
        throw std::invalid_argument(path + " 不是合法的 JSON");
    return doc;
}

core::Instrument find_pool(const std::string& refdata, const std::string& symbol,
                           const std::string& where) {
    if (refdata.empty())
        bad_config(where, "有 Uniswap 账户就要写 refdata");
    for (core::Instrument& i : core::load_refdata(refdata))
        if (i.symbol == symbol && i.venue == core::to_string(core::Venue::UniswapV3Arb))
            return std::move(i);
    bad_config(where, symbol + " 不在 " + refdata + " 里");
}

AccountConfig parse_account(const json& j, const std::string& where, const std::string& state_dir,
                            const std::string& refdata) {
    JsonObject o(j, where);
    AccountConfig a;
    a.id = static_cast<std::uint32_t>(o.integer("account_id", 1, UINT32_MAX));
    a.venue = core::venue_from(o.text("venue"));
    if (a.venue == core::Venue::None)
        bad_config(o.at("venue"), "只能是 binance_um、hyperliquid 或 uniswap_v3_arb");
    const json& symbols = o.need("symbols");
    if (!symbols.is_array() || symbols.empty())
        bad_config(o.at("symbols"), "应该是非空的字符串数组");
    for (const json& s : symbols)
        if (!s.is_string() || !a.symbols.insert(s).second)
            bad_config(o.at("symbols"), "应该是字符串，而且不能重复");
    o.need("max_exposure");
    o.fixed("max_exposure", a.max_exposure);
    o.fixed("day_loss", a.day_loss);
    o.fixed("price_band", a.band);
    o.fixed("price_band_max", a.band_max);
    for (const auto& [key, v] : {std::pair{"day_loss", a.day_loss}, {"price_band_max", a.band_max}})
        if (v >= core::kMoneyOne)
            bad_config(o.at(key), "要小于 1");
    if (a.band > a.band_max || a.band < 10'000)
        bad_config(o.at("price_band"), "要在 0.0001 和 price_band_max 之间");

    json options = json::object();
    if (const json* v = o.find("options"))
        options = *v;
    app::AccountOptions account{.account_id = a.id, .options = o.need("gateway")};
    o.done();
    if (!options.is_object() || !account.options.is_object())
        bad_config(where, "options 和 gateway 应该是对象");
    venues::MarketConfig market;
    if (a.venue == core::Venue::UniswapV3Arb) {
        if (a.symbols.size() != 1)
            bad_config(o.at("symbols"), "Uniswap 账户只能有一个池子");
        market.instruments = {find_pool(refdata, *a.symbols.begin(), o.at("symbols"))};
        // 流水不能和 trader 共用，默认放在自己的目录里。不小心写成了同一个，打开时会抢不到锁
        if (!options.contains("journal_dir"))
            options["journal_dir"] = state_dir + "/journal";
        a.gateway = app::uniswap_config(options, std::move(market), {account});
        try { // 别家的私钥在解析时就验过，这家要到打开客户端才验，--check 走不到那里
            (void)evm::PrivateKey::from_hex(
                std::get<venues::uniswap_v3::Config>(a.gateway).accounts.at(0).private_key);
        } catch (const std::exception& e) {
            bad_config(where + " 的私钥", e.what());
        }
        return a;
    }
    // 守护进程不开仓，用不着杠杆；解析函数要它必填，所以替人填上
    if (account.options.contains("leverage"))
        bad_config(o.at("gateway.leverage"), "守护进程用不到，去掉");
    account.options["leverage"] = 1;
    if (a.venue == core::Venue::BinanceUm) {
        a.gateway = app::binance_config(options, std::move(market), {account});
    } else {
        // 官方每个 IP 每分钟 1200，trader 默认用 800
        if (!options.contains("weight_per_minute"))
            options["weight_per_minute"] = 400;
        a.gateway = app::hyperliquid_config(options, std::move(market), {account});
    }
    return a;
}

} // namespace

Config load_config(const std::string& path) {
    const json doc = parse_file(path);
    JsonObject o(doc, "risk_guard");
    Config c;
    c.state_dir = o.text("state_dir");
    std::int64_t port = c.port, trader_port = c.trader_port, seconds = c.interval.count() / 1000;
    o.integer("port", port, 1, 65535);
    o.integer("trader_port", trader_port, 1, 65535);
    // 上限一分钟：再慢，等发现越线时已经晚了
    o.integer("interval_seconds", seconds, 1, 60);
    c.port = static_cast<std::uint16_t>(port);
    c.trader_port = static_cast<std::uint16_t>(trader_port);
    c.interval = std::chrono::seconds(seconds);
    std::string refdata;
    if (o.find("refdata"))
        refdata = o.text("refdata");
    const json& accounts = o.need("accounts");
    o.done();
    if (!accounts.is_array() || accounts.empty())
        bad_config(o.at("accounts"), "应该是非空的数组");
    std::set<std::uint32_t> ids;
    for (std::size_t i = 0; i < accounts.size(); ++i) {
        const std::string where = "accounts[" + std::to_string(i) + "]";
        c.accounts.push_back(parse_account(accounts[i], where, c.state_dir, refdata));
        if (!ids.insert(c.accounts.back().id).second)
            bad_config(where + ".account_id", "重复了");
    }
    return c;
}

std::vector<std::unique_ptr<Venue>> make_venues(asio::io_context& io, asio::ssl::context& tls,
                                                Config& config) {
    std::vector<std::unique_ptr<Venue>> out;
    std::shared_ptr<venues::hyperliquid::Throttle> throttle;
    for (AccountConfig& a : config.accounts) {
        if (auto* b = std::get_if<venues::binance::Config>(&a.gateway)) {
            // ponytail: 每个币安账户各有一份限频，靠应答里的已用数对齐。账户多了再合成一个客户端
            out.push_back(make_binance(io, tls, std::move(*b), a.symbols));
        } else if (auto* h = std::get_if<venues::hyperliquid::Config>(&a.gateway)) {
            if (!throttle)
                throttle =
                    std::make_shared<venues::hyperliquid::Throttle>(io, h->weight_per_minute);
            out.push_back(make_hyperliquid(io, tls, std::move(*h), a.symbols, throttle));
        } else {
            auto& u = std::get<venues::uniswap_v3::Config>(a.gateway);
            std::filesystem::create_directories(u.journal_dir);
            out.push_back(make_uniswap(io, tls, std::move(u)));
        }
    }
    return out;
}

// ---- 存盘 ----

Marks load_marks(const std::string& path) {
    std::error_code ec;
    if (std::filesystem::status(path, ec).type() == std::filesystem::file_type::not_found)
        return {};
    // 能走到这里的，别的错误（没权限）由 read_all 抛出来
    const json doc = parse_file(path);
    JsonObject o(doc, path);
    o.integer("version", 1, 1);
    const json& accounts = o.need("accounts");
    o.done();
    if (!accounts.is_object())
        bad_config(o.at("accounts"), "应该是对象");
    Marks out;
    for (const auto& [key, value] : accounts.items()) {
        JsonObject a(value, o.at("accounts." + key));
        const auto id = core::parse_fixed(key, 0);
        if (!id || *id < 1 || *id > UINT32_MAX || std::to_string(*id) != key)
            bad_config(o.at("accounts"), "账户号不对");
        Mark m;
        m.day = a.integer("day", 0, 1'000'000);
        const auto start = core::parse_fixed(a.text("day_start"), core::kMoneyExp);
        if (!start || *start < 0)
            bad_config(a.at("day_start"), "应该是不小于 0 的金额");
        m.day_start = *start;
        a.need("tripped");
        a.boolean("tripped", m.tripped);
        if (m.tripped) {
            m.reason = a.text("reason");
            m.tripped_ns = a.integer("tripped_ns", 0, INT64_MAX);
        }
        a.done();
        out.emplace(static_cast<std::uint32_t>(*id), std::move(m));
    }
    return out;
}

std::string to_json(const Marks& marks) {
    json accounts = json::object();
    for (const auto& [id, m] : marks) {
        json& a = accounts[std::to_string(id)] = {
            {"day", m.day},
            {"day_start", core::format_fixed(m.day_start, core::kMoneyExp)},
            {"tripped", m.tripped}};
        if (m.tripped) {
            a["reason"] = m.reason;
            a["tripped_ns"] = m.tripped_ns;
        }
    }
    return json{{"version", 1}, {"accounts", accounts}}
               // 原因里可能有交易所的原文，不是合法的 UTF-8 也要能写出来
               .dump(2, ' ', false, json::error_handler_t::replace) +
           "\n";
}

} // namespace quant::guard

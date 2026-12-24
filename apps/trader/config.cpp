#include "config.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "json_object.hpp"
#include "quant/wasm/input_log.hpp"

namespace quant::trader {

using namespace core;
using app::bad_config;
using app::JsonObject;
using nlohmann::json;

namespace {

void cpu(JsonObject& o, const char* key, int& out) {
    std::int64_t v = -1;
    o.integer(key, v, -1, 1023);
    out = static_cast<int>(v);
}

Venue venue(JsonObject& o, const char* key) {
    const std::string name = o.text(key);
    Venue v = venue_from(name);
    if (v == Venue::None)
        bad_config(o.at(key), "不认识的场所 " + name);
    return v;
}

const json& array(JsonObject& o, const char* key) {
    const json& v = o.need(key);
    if (!v.is_array())
        bad_config(o.at(key), "应该是数组");
    return v;
}

AccountSettings account(const json& j, const std::string& where) {
    JsonObject o(j, where);
    AccountSettings a;
    a.account_id = static_cast<std::uint32_t>(o.integer("account_id", 1, INT32_MAX));
    a.venue = venue(o, "venue");
    const std::string mode = o.text("mode");
    if (mode != "paper" && mode != "live")
        bad_config(o.at("mode"), "只能是 paper 或 live");
    a.mode = mode == "live" ? approval::Mode::Live : approval::Mode::Paper;
    if (a.mode == approval::Mode::Live)
        a.gateway = o.need("gateway");
    else if (o.find("gateway"))
        bad_config(o.at("gateway"), "模拟账户不许配交易所凭证");
    if (const json* v = o.find("algo")) {
        if (*v == "immediate")
            a.algo = oms::Algo::Immediate;
        else if (*v != "passive_then_cross")
            bad_config(o.at("algo"), "只能是 passive_then_cross 或 immediate");
    }
    o.integer("rebalance_bp", a.rebalance_bp, 1, 10'000);
    o.fixed("price_band", a.price_band);
    std::int64_t seconds = a.stale_after_ns / kSecondNs, orders = a.orders_per_window;
    o.integer("stale_after_seconds", seconds, 1, 3600);
    a.stale_after_ns = seconds * kSecondNs;
    o.integer("orders_per_10s", orders, 1, 10'000);
    a.orders_per_window = static_cast<int>(orders);
    o.fixed("day_loss", a.risk.day_loss.limit);
    o.fixed("drawdown", a.risk.drawdown.limit);
    o.fixed("margin_ratio", a.risk.margin_ratio.limit);
    o.fixed("liq_distance", a.risk.liq_distance.limit);
    o.fixed("max_funds", a.risk.max_funds);
    o.done();
    return a;
}

} // namespace

const Instrument* Config::instrument(std::uint32_t id) const {
    auto it = std::find_if(refdata.begin(), refdata.end(),
                           [&](const Instrument& i) { return i.id == id; });
    return it == refdata.end() ? nullptr : &*it;
}

const VenueSettings& Config::venue_of(std::uint32_t account) const {
    return *std::ranges::find(venues, accounts.at(account).venue, &VenueSettings::venue);
}

venues::MarketConfig Config::market_of(const VenueSettings& v, std::int64_t now_ns) const {
    std::vector<Instrument> traded;
    for (std::uint32_t id : v.instruments)
        traded.push_back(*instrument(id));
    return {.instruments = std::move(traded),
            .bars_from_ns = now_ns - now_ns % kMinuteNs - v.history_minutes * kMinuteNs,
            .raw = record_raw};
}

Config load_config(const std::string& path) {
    const std::string text = read_all(path);
    json j;
    try {
        j = json::parse(text);
    } catch (const json::parse_error& e) {
        // 只报位置。e.what() 里带着出错地方的原文，万一有人把密钥直接写进来，就会进日志。
        // byte 从 1 数起，指着读不懂的那个字符，它前面有几个换行就是第几行
        const std::size_t before = std::min(e.byte - std::min<std::size_t>(e.byte, 1), text.size());
        bad_config(path, "不是合法的 JSON，第 " +
                             std::to_string(1 + std::ranges::count(text.substr(0, before), '\n')) +
                             " 行附近");
    }
    JsonObject o(j, "");
    Config c;
    c.refdata_path = o.text("refdata");
    c.refdata = load_refdata(c.refdata_path);
    c.strategies_dir = o.text("strategies_dir");
    c.state_dir = o.text("state_dir");
    c.record_dir = o.text("record_dir");
    c.results_dir = o.text("results_dir");
    for (const auto& k : array(o, "public_keys")) {
        if (!k.is_string())
            bad_config(o.at("public_keys"), "应该是字符串的数组");
        c.public_keys.push_back(k);
    }
    c.admin_port = static_cast<std::uint16_t>(o.integer("admin_port", 0, 65'535));
    o.integer("history_minutes", c.history_minutes, 1, 1440 * 366);
    std::int64_t wait = c.bar_wait_ns / kSecondNs, tick = c.tick_ns / 1'000'000, gb = 10;
    o.integer("bar_wait_seconds", wait, 1, 600);
    o.integer("tick_ms", tick, 1, 1000);
    o.integer("min_free_gb", gb, 0, 100'000);
    c.bar_wait_ns = wait * kSecondNs;
    c.tick_ns = tick * 1'000'000;
    c.min_free_bytes = gb << 30;
    o.boolean("record_raw", c.record_raw);
    if (const json* v = o.find("idle_strategy")) {
        if (*v == "busy_spin")
            c.idle = IdleStrategy::BusySpin;
        else if (*v != "backoff")
            bad_config("idle_strategy", "只能是 backoff 或 busy_spin");
    }
    if (const json* v = o.find("cpu")) {
        JsonObject cpus(*v, "cpu");
        cpu(cpus, "core", c.cpu_core);
        cpu(cpus, "strategy", c.cpu_strategy);
        cpu(cpus, "recorder", c.cpu_recorder);
        cpu(cpus, "admin", c.cpu_admin);
        cpus.done();
    }
    for (const auto& item : array(o, "venues")) {
        JsonObject v(item, "venues[" + std::to_string(c.venues.size()) + "]");
        VenueSettings s;
        s.venue = venue(v, "name");
        s.gateway = v.text("gateway");
        if (const json* options = v.find("options"))
            s.options = *options;
        for (const auto& id : array(v, "instruments")) {
            const Instrument* i = id.is_number_unsigned() && id.get<std::uint64_t>() <= INT32_MAX
                                      ? c.instrument(id)
                                      : nullptr;
            if (!i || venue_from(i->venue) != s.venue)
                bad_config(v.at("instruments"), "refdata 里 " + std::string(to_string(s.venue)) +
                                                    " 没有品种 " + id.dump());
            if (std::ranges::find(s.instruments, i->id) != s.instruments.end())
                bad_config(v.at("instruments"), "品种 " + id.dump() + " 写了两次");
            s.instruments.push_back(i->id);
        }
        if (s.instruments.empty())
            bad_config(v.at("instruments"), "至少要有一个品种");
        s.history_minutes = c.history_minutes;
        v.integer("history_minutes", s.history_minutes, 1, c.history_minutes);
        cpu(v, "cpu", s.cpu);
        v.done();
        if (std::any_of(c.venues.begin(), c.venues.end(),
                        [&](const VenueSettings& x) { return x.venue == s.venue; }))
            bad_config("venues", "同一个场所写了两次");
        c.venues.push_back(std::move(s));
    }
    if (c.venues.empty())
        bad_config("venues", "至少要有一个场所");
    for (const auto& item : array(o, "accounts")) {
        AccountSettings a = account(item, "accounts[" + std::to_string(c.accounts.size()) + "]");
        if (std::none_of(c.venues.begin(), c.venues.end(),
                         [&](const VenueSettings& v) { return v.venue == a.venue; }))
            bad_config("accounts", "账户 " + std::to_string(a.account_id) + " 的场所没有配置");
        if (!c.accounts.emplace(a.account_id, a).second)
            bad_config("accounts", "账户号 " + std::to_string(a.account_id) + " 重复");
    }
    o.done();

    const std::string all = text + '\0' + read_all(c.refdata_path);
    for (auto b : wasm::sha256({reinterpret_cast<const std::uint8_t*>(all.data()), all.size()})) {
        constexpr char kDigits[] = "0123456789abcdef";
        c.sha256 += {kDigits[b >> 4], kDigits[b & 15]};
    }
    return c;
}

oms::AccountConfig make_account(const Config& config, const AccountSpec& spec) {
    auto it = config.accounts.find(spec.account_id);
    if (it == config.accounts.end())
        throw std::invalid_argument("这台机器没有账户 " + std::to_string(spec.account_id));
    const AccountSettings& s = it->second;
    if (spec.capital <= 0 || spec.leverage_bp <= 0 || spec.bar_minutes == 0)
        throw std::invalid_argument("资金、杠杆、K 线周期都必须大于 0");

    oms::AccountConfig a;
    a.oms.start_sec = spec.start_sec;
    a.oms.strategy_id = spec.strategy_id;
    a.oms.account_id = spec.account_id;
    a.oms.venue = s.venue;
    a.oms.capital = spec.capital;
    a.oms.leverage_bp = spec.leverage_bp;
    a.oms.rebalance_threshold = mul_div_round(spec.capital, s.rebalance_bp, 10'000);
    a.oms.algo = s.algo;
    risk::Limits& l = a.oms.limits;
    const Money budget = mul_div_round(spec.capital, spec.leverage_bp, 10'000);
    for (std::uint32_t id : spec.instruments) {
        const Instrument* i = config.instrument(id);
        if (!i)
            throw std::invalid_argument("refdata 里没有品种 " + std::to_string(id));
        a.instruments.push_back(*i);
        if (i->kind == Kind::Spot && spec.leverage_bp > 10'000)
            throw std::invalid_argument("现货没有杠杆，不能大于 1 倍");
        l.instruments[id] = {.max_order_notional = 2 * budget,
                             .max_order_qty = INT64_MAX,
                             .max_position_notional = 2 * budget};
    }
    l.price_band = s.price_band;
    l.strategy_max_gross = l.account_max_gross = 2 * budget;
    l.max_leverage_bp = 3 * spec.leverage_bp;
    l.strategy_orders_per_window = l.venue_orders_per_window = s.orders_per_window;
    l.stale_after_ns = s.stale_after_ns;
    l.max_consecutive_rejects = 10;
    a.risk = s.risk;
    a.marks = spec.marks;
    a.disabled = spec.disabled;
    a.leftovers = spec.leftovers;
    a.bar_ns = spec.bar_minutes * kMinuteNs;
    return a;
}

} // namespace quant::trader

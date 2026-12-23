#include "config.hpp"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>

#include "quant/wasm/input_log.hpp"

namespace quant::trader {

using namespace core;
using nlohmann::json;

namespace {

[[noreturn]] void bad(const std::string& where, const std::string& why) {
    throw std::invalid_argument("配置 " + where + "：" + why);
}

// 一个 JSON 对象，取过的字段记下来，最后有剩的就是写错了名字。
class Object {
public:
    Object(const json& j, std::string where) : j_(j), where_(std::move(where)) {
        if (!j.is_object())
            bad(where_, "应该是对象");
    }
    const json* find(const char* key) {
        seen_.insert(key);
        auto it = j_.find(key);
        return it == j_.end() ? nullptr : &*it;
    }
    const json& need(const char* key) {
        const json* v = find(key);
        if (!v)
            bad(at(key), "没有写");
        return *v;
    }
    std::string text(const char* key) {
        const json& v = need(key);
        if (!v.is_string() || v.get_ref<const std::string&>().empty())
            bad(at(key), "应该是非空的字符串");
        return v;
    }
    void integer(const char* key, std::int64_t& out, std::int64_t lo, std::int64_t hi) {
        const json* v = find(key);
        if (!v)
            return;
        // 无符号的大数转成 int64 会变负，先比范围
        if (!v->is_number_integer() ||
            (v->is_number_unsigned() && v->get<std::uint64_t>() > std::uint64_t{INT64_MAX}))
            bad(at(key), "应该是整数");
        const auto n = v->get<std::int64_t>();
        if (n < lo || n > hi)
            bad(at(key), "要在 " + std::to_string(lo) + " 到 " + std::to_string(hi) + " 之间");
        out = n;
    }
    std::int64_t integer(const char* key, std::int64_t lo, std::int64_t hi) {
        need(key);
        std::int64_t v = 0;
        integer(key, v, lo, hi);
        return v;
    }
    // 十进制字符串，8 位小数，正数。金额和比例都用它。
    void fixed(const char* key, std::int64_t& out) {
        const json* v = find(key);
        if (!v)
            return;
        std::optional<std::int64_t> n;
        if (v->is_string())
            n = parse_fixed(v->get_ref<const std::string&>(), kMoneyExp);
        if (!n || *n <= 0)
            bad(at(key), "应该是写成字符串的正数，最多 8 位小数");
        out = *n;
    }
    void boolean(const char* key, bool& out) {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_boolean())
            bad(at(key), "应该是 true 或 false");
        out = *v;
    }
    std::string at(const std::string& key) const { return where_ + "." + key; }
    void done() const {
        for (const auto& [key, value] : j_.items())
            if (!seen_.contains(key))
                bad(at(key), "不认识这个字段");
    }

private:
    const json& j_;
    std::string where_;
    std::set<std::string> seen_;
};

void cpu(Object& o, const char* key, int& out) {
    std::int64_t v = -1;
    o.integer(key, v, -1, 1023);
    out = static_cast<int>(v);
}

Venue venue(Object& o, const char* key) {
    const std::string name = o.text(key);
    Venue v = venue_from(name);
    if (v == Venue::None)
        bad(o.at(key), "不认识的场所 " + name);
    return v;
}

const json& array(Object& o, const char* key) {
    const json& v = o.need(key);
    if (!v.is_array())
        bad(o.at(key), "应该是数组");
    return v;
}

AccountSettings account(const json& j, const std::string& where) {
    Object o(j, where);
    AccountSettings a;
    a.account_id = static_cast<std::uint32_t>(o.integer("account_id", 1, INT32_MAX));
    a.venue = venue(o, "venue");
    const std::string mode = o.text("mode");
    if (mode != "paper" && mode != "live")
        bad(o.at("mode"), "只能是 paper 或 live");
    a.mode = mode == "live" ? approval::Mode::Live : approval::Mode::Paper;
    if (a.mode == approval::Mode::Paper) {
        o.need("paper_cash");
        o.fixed("paper_cash", a.paper_cash);
        if (o.find("gateway"))
            bad(o.at("gateway"), "模拟账户不许配交易所凭证");
    } else {
        a.gateway = o.need("gateway");
    }
    if (const json* v = o.find("algo")) {
        if (*v == "immediate")
            a.algo = oms::Algo::Immediate;
        else if (*v != "passive_then_cross")
            bad(o.at("algo"), "只能是 passive_then_cross 或 immediate");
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

std::vector<Instrument> Config::instruments_of(Venue v) const {
    std::vector<Instrument> out;
    std::copy_if(refdata.begin(), refdata.end(), std::back_inserter(out),
                 [&](const Instrument& i) { return venue_from(i.venue) == v; });
    return out;
}

Config load_config(const std::string& path) {
    const std::string text = read_all(path);
    json j;
    try {
        j = json::parse(text);
    } catch (const json::parse_error& e) {
        // 只报位置。e.what() 里带着出错地方的原文，而实盘账户的密钥就写在这个文件里。
        // byte 从 1 数起，指着读不懂的那个字符，它前面有几个换行就是第几行
        const std::size_t before = std::min(e.byte - std::min<std::size_t>(e.byte, 1), text.size());
        bad(path, "不是合法的 JSON，第 " +
                      std::to_string(1 + std::ranges::count(text.substr(0, before), '\n')) +
                      " 行附近");
    }
    Object o(j, "");
    Config c;
    c.refdata_path = o.text("refdata");
    c.refdata = load_refdata(c.refdata_path);
    c.strategies_dir = o.text("strategies_dir");
    c.state_dir = o.text("state_dir");
    c.record_dir = o.text("record_dir");
    c.results_dir = o.text("results_dir");
    for (const auto& k : array(o, "public_keys")) {
        if (!k.is_string())
            bad(o.at("public_keys"), "应该是字符串的数组");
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
            bad("idle_strategy", "只能是 backoff 或 busy_spin");
    }
    if (const json* v = o.find("cpu")) {
        Object cpus(*v, "cpu");
        cpu(cpus, "core", c.cpu_core);
        cpu(cpus, "strategy", c.cpu_strategy);
        cpu(cpus, "recorder", c.cpu_recorder);
        cpu(cpus, "admin", c.cpu_admin);
        cpus.done();
    }
    for (const auto& item : array(o, "venues")) {
        Object v(item, "venues[" + std::to_string(c.venues.size()) + "]");
        VenueSettings s;
        s.venue = venue(v, "name");
        s.gateway = v.text("gateway");
        if (const json* options = v.find("options"))
            s.options = *options;
        cpu(v, "cpu", s.cpu);
        v.done();
        if (std::any_of(c.venues.begin(), c.venues.end(),
                        [&](const VenueSettings& x) { return x.venue == s.venue; }))
            bad("venues", "同一个场所写了两次");
        if (c.instruments_of(s.venue).empty())
            bad("venues", std::string(to_string(s.venue)) + " 在 refdata 里没有品种");
        c.venues.push_back(std::move(s));
    }
    if (c.venues.empty())
        bad("venues", "至少要有一个场所");
    for (const auto& item : array(o, "accounts")) {
        AccountSettings a = account(item, "accounts[" + std::to_string(c.accounts.size()) + "]");
        if (std::none_of(c.venues.begin(), c.venues.end(),
                         [&](const VenueSettings& v) { return v.venue == a.venue; }))
            bad("accounts", "账户 " + std::to_string(a.account_id) + " 的场所没有配置");
        if (!c.accounts.emplace(a.account_id, a).second)
            bad("accounts", "账户号 " + std::to_string(a.account_id) + " 重复");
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

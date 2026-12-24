#include "quant/core/refdata.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace quant::core {
namespace {

// [[start_ns, end_ns 或 null], …]。类型写错的要报错：nlohmann 会把小数悄悄截成整数。
std::vector<Member> parse_members(const nlohmann::json& j, const std::string& symbol) {
    std::vector<Member> out;
    bool ok = j.is_array() && !j.empty();
    for (std::size_t k = 0; ok && k < j.size(); ++k) {
        const auto& m = j[k];
        ok = m.is_array() && m.size() == 2 && m[0].is_number_integer() &&
             (m[1].is_null() || m[1].is_number_integer());
        if (ok)
            out.push_back(
                {m[0].get<std::int64_t>(), m[1].is_null() ? INT64_MAX : m[1].get<std::int64_t>()});
    }
    if (!ok)
        throw std::invalid_argument(symbol +
                                    "：members 要写成 [[起, 止], …]，单位纳秒，止可以是 null");
    return out;
}

} // namespace

std::int64_t Instrument::next_listed(std::int64_t at) const {
    if (members.empty())
        return at;
    auto m = std::ranges::find_if(members, [&](const Member& x) { return at < x.end_ns; });
    return m == members.end() ? INT64_MAX : std::max(at, m->start_ns);
}

void validate(const Instrument& i) {
    auto fail = [&](const char* why) { throw std::invalid_argument(i.symbol + "：" + why); };
    if (i.price_exp < 0 || i.qty_exp < 0 || i.price_exp + i.qty_exp > kMoneyExp)
        fail("price_exp + qty_exp 必须在 0 到 8 之间");
    if (i.tick <= 0 || i.lot <= 0)
        fail("tick 和 lot 必须大于 0");
    if (i.min_notional < 0)
        fail("min_notional 不能是负数");
    if (i.taker_fee < 0 || i.taker_fee >= kMoneyOne)
        fail("taker_fee 必须在 [0, 1) 内");
    if (i.maker_fee <= -kMoneyOne || i.maker_fee >= kMoneyOne)
        fail("maker_fee 必须在 (-1, 1) 内");
    if (i.slippage < 0 || i.slippage >= kMoneyOne)
        fail("slippage 必须在 [0, 1) 内");
    if (i.half_spread_ticks < 1)
        fail("half_spread_ticks 至少是 1");
    for (std::size_t k = 0; k < i.members.size(); ++k)
        if (i.members[k].start_ns >= i.members[k].end_ns ||
            (k > 0 && i.members[k].start_ns < i.members[k - 1].end_ns))
            fail("members 的每一段要起早于止，从早到晚排，不能重叠");
    if (i.kind == Kind::Spot) {
        const Pool& p = i.pool;
        if (p.base_decimals < i.qty_exp || p.base_decimals > 18 || p.quote_decimals < 0 ||
            p.quote_decimals > kMoneyExp || i.price_exp + p.base_decimals < p.quote_decimals)
            fail("池子的小数位不对");
        if (p.gas_units <= 0)
            fail("gas_units 必须大于 0");
        if (p.max_impact <= 0 || p.max_impact >= kMoneyOne)
            fail("max_impact 必须在 (0, 1) 内");
        if (i.taker_fee % 100 != 0)
            fail("池子的费率要能用百万分之一表示");
    }
}

std::vector<Instrument> load_refdata(const std::string& path) {
    std::ifstream in(path);
    if (!in)
        throw std::runtime_error("打不开 " + path);
    auto doc = nlohmann::json::parse(in);
    std::vector<Instrument> out;
    for (const auto& j : doc.at("instruments")) {
        Instrument i;
        i.id = j.at("id").get<std::uint32_t>();
        i.symbol = j.at("symbol").get<std::string>();
        // 场所和类型必须写明，不给默认值：现货被当成永续，回测就会让它做空。
        i.venue = j.at("venue").get<std::string>();
        auto kind = j.at("kind").get<std::string>();
        if (kind != "perp" && kind != "spot")
            throw std::invalid_argument(i.symbol + "：kind 只能是 perp 或 spot，不是 " + kind);
        i.kind = kind == "spot" ? Kind::Spot : Kind::Perp;
        i.price_exp = j.at("price_exp").get<int>();
        i.qty_exp = j.at("qty_exp").get<int>();
        auto fixed = [&](const char* key, int exp) {
            auto text = j.at(key).get<std::string>();
            auto value = parse_fixed(text, exp);
            if (!value)
                throw std::invalid_argument(i.symbol + "：" + key + " = \"" + text + "\" 按 " +
                                            std::to_string(exp) + " 位小数解析不了");
            return *value;
        };
        i.tick = fixed("tick", i.price_exp);
        i.lot = fixed("lot", i.qty_exp);
        i.min_notional = fixed("min_notional", kMoneyExp);
        i.maker_fee = fixed("maker_fee", kMoneyExp);
        i.taker_fee = fixed("taker_fee", kMoneyExp);
        i.slippage = fixed("slippage", kMoneyExp);
        i.half_spread_ticks = j.value("half_spread_ticks", std::int64_t{1});
        i.price_from = j.value("price_from", "");
        if (j.contains("members"))
            i.members = parse_members(j["members"], i.symbol);
        if (i.kind == Kind::Spot) {
            const auto& pool = j.at("pool");
            i.pool.base_decimals = pool.at("base_decimals").get<int>();
            i.pool.quote_decimals = pool.at("quote_decimals").get<int>();
            i.pool.gas_units = pool.at("gas_units").get<std::int64_t>();
            auto impact = parse_fixed(pool.at("max_impact").get<std::string>(), kMoneyExp);
            if (!impact)
                throw std::invalid_argument(i.symbol + "：max_impact 解析不了");
            i.pool.max_impact = *impact;
        }
        validate(i);
        for (const auto& other : out)
            if (other.id == i.id)
                throw std::invalid_argument(i.symbol + "：id 和 " + other.symbol + " 重复");
        out.push_back(std::move(i));
    }
    return out;
}

} // namespace quant::core

#include "quant/core/refdata.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ranges>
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

CorpAction parse_action(const nlohmann::json& j) {
    CorpAction a{.ex_date = j.at("ex_date").get<std::string>()};
    const auto who = j.at("symbol").get<std::string>() + " " + a.ex_date;
    auto fail = [&](const std::string& why) {
        throw std::invalid_argument("corp_actions.json 里 " + who + "：" + why);
    };
    auto integer = [&](const nlohmann::json& from, const char* key) {
        const auto& v = from.at(key);
        if (!v.is_number_integer() && !v.is_null())
            fail(std::string(key) + " 要写成整数");
        return v.is_null() ? 0 : v.get<std::int64_t>();
    };
    const auto kind = j.at("kind").get<std::string>();
    if (kind != "cash_dividend" && kind != "split")
        fail("不认识 " + kind);
    a.kind = kind == "split" ? CorpAction::Kind::Split : CorpAction::Kind::Dividend;
    a.reduce_only_ns = integer(j, "reduce_only_ns");
    a.effective_ns = integer(j, "effective_ns");
    a.resume_ns = integer(j, "resume_ns");
    for (const auto& v : j.at("versions")) {
        auto& out =
            a.versions.emplace_back(CorpAction::Version{.known_ns = integer(v, "known_ns")});
        if (a.kind == CorpAction::Kind::Split) {
            out.shares_new = integer(v, "shares_new");
            out.shares_old = integer(v, "shares_old");
            if (out.shares_new <= 0 || out.shares_old <= 0)
                fail("股数必须大于 0");
        } else if (auto amount = parse_fixed(v.at("amount").get<std::string>(), kMoneyExp);
                   amount && *amount > 0)
            out.amount = *amount;
        else
            fail("分红的金额不对");
    }
    if (a.effective_ns <= 0)
        fail("没写 effective_ns");
    // 停盘时还没人知道的拆股，躲不开也换算不了，不能悄悄跳过
    if (a.kind == CorpAction::Kind::Split &&
        (a.resume_ns <= a.effective_ns || !a.known(a.effective_ns)))
        fail("拆股要在停盘之前就公布，恢复要晚于停盘");
    if (a.versions.empty())
        fail("一个版本都没有");
    return a;
}

// 股票合约的分红和拆股。没有这份文件不算错：actions_until_ns 留着 0，谁要用谁拒绝。
void load_actions(const std::filesystem::path& path, std::vector<Instrument>& instruments) {
    std::ifstream in(path);
    if (!in)
        return;
    try {
        const auto doc = nlohmann::json::parse(in);
        for (auto& i : instruments) {
            if (i.market.empty())
                continue;
            i.actions_until_ns = doc.at("through_ns").get<std::int64_t>();
            for (const auto& j : doc.at("actions"))
                if (j.at("venue") == i.venue && j.at("symbol") == i.symbol)
                    i.actions.push_back(parse_action(j));
            std::ranges::stable_sort(i.actions, {}, &CorpAction::price_ns);
        }
    } catch (const nlohmann::json::exception& e) {
        throw std::runtime_error(path.string() + " 读不了，用 research.events.actions 重新导出：" +
                                 e.what());
    }
}

} // namespace

const CorpAction::Version* CorpAction::known(std::int64_t at) const {
    auto late = std::views::reverse(versions);
    auto v = std::ranges::find_if(late, [&](const Version& x) { return x.known_ns <= at; });
    return v == late.end() ? nullptr : &*v;
}

bool Instrument::reduce_only_at(std::int64_t at) const {
    return std::ranges::any_of(actions, [&](const CorpAction& a) {
        return a.reduce_only_ns > 0 && a.reduce_only_ns <= at && at < a.resume_ns;
    });
}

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
        i.market = j.value("market", "");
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
    load_actions(std::filesystem::path(path).replace_filename("corp_actions.json"), out);
    return out;
}

} // namespace quant::core

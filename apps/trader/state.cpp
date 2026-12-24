#include "state.hpp"

#include <filesystem>
#include <stdexcept>

namespace quant::trader {

using nlohmann::json;

namespace {

json marks_json(const risk::EquityMarks& m) {
    return {{"day", m.day}, {"day_start", m.day_start}, {"peak", m.peak}};
}
risk::EquityMarks marks_from(const json& j) {
    return {.day = j.at("day"), .day_start = j.at("day_start"), .peak = j.at("peak")};
}

// 品种号 → 数量。JSON 的键只能是字符串，写成一对对的数组省得来回转
json leftovers_json(const std::map<std::uint32_t, std::int64_t>& m) {
    json out = json::array();
    for (const auto& [id, qty] : m)
        out.push_back({{"instrument_id", id}, {"position", qty}});
    return out;
}
std::map<std::uint32_t, std::int64_t> leftovers_from(const json& j) {
    std::map<std::uint32_t, std::int64_t> out;
    for (const auto& x : j)
        out[x.at("instrument_id")] = x.at("position");
    return out;
}

template <class E> E enum_from(const json& j, E last) {
    const auto v = j.get<std::uint32_t>();
    if (v > static_cast<std::uint32_t>(last))
        throw std::runtime_error("不认识的枚举值 " + std::to_string(v));
    return static_cast<E>(v);
}

} // namespace

json to_json(const SavedState& s) {
    json circuits = json::array(), accounts = json::object(), leftovers = json::object();
    for (const auto& [key, t] : s.circuits)
        circuits.push_back({{"scope", key.first},
                            {"id", key.second},
                            {"state", t.state},
                            {"reason", t.reason},
                            {"value", t.value},
                            {"limit", t.limit},
                            {"instrument_id", t.instrument_id}});
    for (const auto& [id, a] : s.accounts)
        accounts[std::to_string(id)] = {{"strategy_id", a.strategy_id},
                                        {"marks", marks_json(a.marks)},
                                        {"fees", a.fees},
                                        {"funding", a.funding},
                                        {"gas", a.gas}};
    for (const auto& [id, m] : s.leftovers)
        leftovers[std::to_string(id)] = leftovers_json(m);
    return {{"version", 1},         {"start_sec", s.start_sec}, {"circuits", circuits},
            {"accounts", accounts}, {"disabled", s.disabled},   {"leftovers", leftovers}};
}

SavedState state_from_json(const json& j) {
    if (j.at("version") != 1)
        throw std::runtime_error("版本不认识");
    SavedState s;
    s.start_sec = j.at("start_sec");
    for (const auto& c : j.at("circuits")) {
        const auto scope = enum_from(c.at("scope"), risk::Scope::Strategy);
        s.circuits[{scope, c.at("id")}] = {
            .scope = scope,
            .state = enum_from(c.at("state"), risk::CircuitState::Flatten),
            .reason = enum_from(c.at("reason"), risk::Reason::StrategyOffline),
            .value = c.at("value"),
            .limit = c.at("limit"),
            .instrument_id = c.at("instrument_id")};
    }
    for (const auto& [id, a] : j.at("accounts").items())
        s.accounts[static_cast<std::uint32_t>(std::stoul(id))] = {
            .strategy_id = a.at("strategy_id"),
            .marks = marks_from(a.at("marks")),
            .fees = a.at("fees"),
            .funding = a.at("funding"),
            .gas = a.value("gas", Money{0})}; // 后来加的，以前的存盘里没有
    s.disabled = j.at("disabled").get<std::set<std::uint32_t>>();
    for (const auto& [id, m] : j.at("leftovers").items())
        s.leftovers[static_cast<std::uint32_t>(std::stoul(id))] = leftovers_from(m);
    return s;
}

SavedState load_state(const std::string& path) {
    if (!std::filesystem::exists(path))
        return {};
    try {
        return state_from_json(json::parse(read_all(path)));
    } catch (const std::exception& e) {
        throw std::runtime_error("熔断存盘 " + path + " 读不懂，不能当成没有熔断，先人工检查：" +
                                 e.what());
    }
}

void save_state(const std::string& path, const SavedState& s) {
    write_atomically(path, to_json(s).dump(2) + "\n");
}

json to_json(const AccountSpec& s) {
    return {{"strategy_id", s.strategy_id}, {"account_id", s.account_id},
            {"capital", s.capital},         {"leverage_bp", s.leverage_bp},
            {"bar_minutes", s.bar_minutes}, {"instruments", s.instruments},
            {"start_sec", s.start_sec},     {"disabled", s.disabled},
            {"marks", marks_json(s.marks)}, {"leftovers", leftovers_json(s.leftovers)}};
}

AccountSpec spec_from_json(const json& j) {
    AccountSpec s;
    s.strategy_id = j.at("strategy_id");
    s.account_id = j.at("account_id");
    s.capital = j.at("capital");
    s.leverage_bp = j.at("leverage_bp");
    s.bar_minutes = j.at("bar_minutes");
    s.instruments = j.at("instruments").get<std::vector<std::uint32_t>>();
    s.start_sec = j.at("start_sec");
    s.disabled = j.at("disabled");
    s.marks = marks_from(j.at("marks"));
    s.leftovers = leftovers_from(j.at("leftovers"));
    return s;
}

} // namespace quant::trader

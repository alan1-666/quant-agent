#include "check.hpp"

#include <cerrno>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "gateway_factory.hpp"
#include "state.hpp"
#include "strategies.hpp"

namespace quant::trader {

namespace fs = std::filesystem;
using core::format_fixed;
using core::kMoneyExp;
using std::to_string;

namespace {

// 目录在就要能写；不在，启动时会自己建，那么最近的上一级要能写。
void need_writable(const std::string& dir) {
    fs::path p = fs::absolute(dir);
    while (!fs::exists(p) && p.has_relative_path())
        p = p.parent_path();
    if (!fs::is_directory(p))
        throw std::runtime_error(p.string() + " 不是目录");
    if (::access(p.c_str(), W_OK | X_OK) != 0)
        throw std::runtime_error(p.string() + " 写不进去：" +
                                 std::system_category().message(errno));
}

std::string ids(const std::vector<std::uint32_t>& list) {
    std::string out;
    for (std::uint32_t id : list)
        out += (out.empty() ? "" : "、") + to_string(id);
    return out;
}

} // namespace

std::string check(const Config& config, std::int64_t now) {
    std::string out;
    for (const auto& dir : {config.state_dir, config.record_dir, config.results_dir})
        need_writable(dir);
    load_state(config.state_dir + "/state.json");

    for (const VenueSettings& v : config.venues) {
        const std::string name(core::to_string(v.venue));
        const auto market = config.market_of(v, now);
        try {
            check_gateway(v, market, live_accounts(config, v.venue));
        } catch (const std::exception& e) {
            throw std::invalid_argument("场所 " + name + "：" + e.what());
        }
        out += "场所 " + name + "：网关 " + v.gateway + "，" +
               to_string(market.instruments.size()) + " 个品种，启动时补 " +
               to_string(v.history_minutes) + " 分钟历史\n";
    }
    for (const auto& [id, a] : config.accounts)
        out += "账户 " + to_string(id) + "：" + std::string(core::to_string(a.venue)) +
               (a.mode == approval::Mode::Live
                    ? "，实盘，会真的下单\n"
                    : "，模拟，起始资金 " + format_fixed(a.paper_cash, kMoneyExp) + "\n");

    const approval::Policy policy = policy_of(config);
    std::map<std::uint32_t, std::uint32_t> owner; // 账户 → 占用它的策略
    std::vector<std::string> names;
    try {
        names = approval::list(config.strategies_dir);
    } catch (const std::exception& e) {
        return out + "一个策略都不会加载，策略目录读不了：" + e.what() + "\n";
    }
    if (names.empty())
        out += "策略目录是空的\n";
    for (const std::string& name : names) {
        out += "策略 " + name + "：";
        try {
            const auto m = approval::load(config.strategies_dir, name, policy, now);
            AccountSpec spec = spec_of(m);
            confirm(config, spec, backtest::StrategyHost(m.wasm, config.refdata));
            if (const auto [it, first] = owner.emplace(m.account_id, m.strategy_id); !first)
                throw std::invalid_argument("账户 " + to_string(m.account_id) + " 已经被策略 " +
                                            to_string(it->second) + " 占用");
            out += "账户 " + to_string(m.account_id) + "，资金 " +
                   format_fixed(m.capital, kMoneyExp) + "，杠杆 " + format_fixed(m.leverage_bp, 4) +
                   " 倍，品种 " + ids(spec.instruments) + "，" + to_string(spec.bar_minutes) +
                   " 分钟线，模块 " + m.sha256.substr(0, 12) + "\n";
        } catch (const std::exception& e) {
            out += std::string("不会加载。") + e.what() + "\n";
        }
    }
    return out;
}

} // namespace quant::trader

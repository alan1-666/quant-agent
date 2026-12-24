#include "check.hpp"

#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "gateway_factory.hpp"
#include "paper_gateway.hpp"
#include "state.hpp"
#include "strategies.hpp"
#include "trial_compile.hpp"

namespace quant::trader {

namespace fs = std::filesystem;
using core::format_fixed;
using core::kMoneyExp;
using std::to_string;

namespace {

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
        need_writable_dir(dir);
    // 用别的用户试跑过一次，锁文件就归了那个用户，目录能写也没用
    if (const std::string lock = config.state_dir + "/lock"; fs::exists(lock))
        need_writable_file(lock);
    load_state(config.state_dir + "/state.json");
    load_orphans(config.state_dir);

    for (const VenueSettings& v : config.venues) {
        const std::string name(core::to_string(v.venue));
        const auto market = config.market_of(v, now);
        // 只查已经有存盘的：没有的，构造时会新建一份。只看读不读得懂，不管是哪个策略的
        std::map<std::uint32_t, std::uint32_t> paper;
        for (const auto& [id, a] : config.accounts)
            if (a.venue == v.venue && a.mode == approval::Mode::Paper &&
                fs::exists(PaperGateway::path_of(config.state_dir, id)))
                paper[id] = 0;
        try {
            check_gateway(v, market, live_accounts(config, v.venue));
            Events ignored;
            PaperGateway(nullptr, market.instruments, paper, {}, config.state_dir, core::utc_now_ns,
                         ignored);
        } catch (const std::exception& e) {
            throw std::invalid_argument("场所 " + name + "：" + e.what());
        }
        out += "场所 " + name + "：网关 " + v.gateway + "，" +
               to_string(market.instruments.size()) + " 个品种，启动时补 " +
               to_string(v.history_minutes) + " 分钟历史\n";
    }
    for (const auto& [id, a] : config.accounts)
        out += "账户 " + to_string(id) + "：" + std::string(core::to_string(a.venue)) +
               (a.mode == approval::Mode::Live ? "，实盘，会真的下单\n"
                                               : "，模拟，资金按分到的策略来\n");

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
            if (m.issued_at_ns == 0) // 没签名的先试编，和 trader 加载时一样
                if (const auto why = TrialCompile(config.program, m.wasm).wait(); !why.empty())
                    throw std::invalid_argument(why);
            confirm(config, spec,
                    backtest::StrategyHost(m.wasm, config.refdata, limits_for(m.issued_at_ns)),
                    now);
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

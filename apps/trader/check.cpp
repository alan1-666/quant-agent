#include "check.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iterator>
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
    const std::vector<AccountSpec> in_use = load_orphans(config.state_dir);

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
    std::map<std::uint32_t, AccountSpec> owner; // 账户 → 占用它的策略
    std::map<std::string, std::string> refused; // 策略 → 为什么不会加载
    std::vector<std::string> names;
    try {
        names = approval::list(config.strategies_dir);
        if (names.empty())
            out += "策略目录是空的\n";
    } catch (const std::exception& e) {
        out += std::string("一个策略都不会加载，策略目录读不了：") + e.what() + "\n";
    }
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
            if (const auto [it, first] = owner.emplace(m.account_id, spec); !first)
                throw std::invalid_argument("账户 " + to_string(m.account_id) + " 已经被策略 " +
                                            to_string(it->second.strategy_id) + " 占用");
            out += "账户 " + to_string(m.account_id) + "，资金 " +
                   format_fixed(m.capital, kMoneyExp) + "，杠杆 " + format_fixed(m.leverage_bp, 4) +
                   " 倍，品种 " + ids(spec.instruments) + "，" + to_string(spec.bar_minutes) +
                   " 分钟线，模块 " + m.sha256.substr(0, 12) + "\n";
        } catch (const std::exception& e) {
            out += std::string("不会加载。") + e.what() + "\n";
            refused[name] = e.what();
        }
    }
    for (const AccountSpec& o : in_use) {
        const auto next = owner.find(o.account_id);
        const bool goes_on = next != owner.end() && next->second.strategy_id == o.strategy_id;
        std::string lost;
        try {
            if (!goes_on)
                make_account(config, o); // 启动时要把它建回来平仓，建不出来就没人管
            // 模拟账户不用看：没列出的品种有持仓的话，上面读存盘时就报错了
            if (config.accounts.at(o.account_id).mode == approval::Mode::Live) {
                const auto& traded = config.venue_of(o.account_id).instruments;
                std::vector<std::uint32_t> gone;
                std::ranges::copy_if(o.instruments, std::back_inserter(gone), [&](auto id) {
                    // 成员会变的策略声明的是历次名单，接着跑的允许有没列出的
                    return std::ranges::find(traded, id) == traded.end() &&
                           !(goes_on && std::ranges::find(next->second.instruments, id) !=
                                            next->second.instruments.end());
                });
                if (!gone.empty())
                    lost = "它的场所的 instruments 里没有品种 " + ids(gone) +
                           "，有仓位也认不出、平不掉";
            }
        } catch (const std::exception& e) {
            lost = e.what();
        }
        if (lost.empty())
            continue;
        const std::string strategy = to_string(o.strategy_id);
        if (const auto why = refused.find(strategy); why != refused.end())
            lost += "（策略 " + strategy + " 不会加载：" + why->second + "）";
        throw std::invalid_argument("账户 " + to_string(o.account_id) +
                                    " 还在用（loaded.json 里有它），可能有仓位，" +
                                    "按现在的配置却管不了：" + lost + "。先把配置改回去，让策略 " +
                                    strategy + " 平仓下线，等它从 loaded.json 里消失再改");
    }
    return out;
}

} // namespace quant::trader

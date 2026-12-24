#pragma once

// 重启后要接着用的核心状态：没被人恢复的熔断、亏损和回撤的参照点、停用的策略。
// 核心线程不写文件：它把变化发给 admin 线程，由 admin 写。所以崩溃时可能丢掉最后几十毫秒的变化。
//
// 文件在，但读不懂，就不启动：当成「没有熔断」的话，一次崩溃就绕过了「恢复只能人工」。

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "common.hpp"
#include "quant/risk/circuit.hpp"
#include "quant/risk/realtime.hpp"

namespace quant::trader {

struct SavedState {
    std::uint32_t start_sec = 0; // 用过的最大的启动秒数。订单号靠它不重复
    using LevelKey = std::pair<core::AdminCmd::Scope, std::uint32_t>;
    std::map<LevelKey, risk::Trigger> circuits; // 只存锁住的
    struct Account {
        std::uint32_t strategy_id{}; // 换了策略，参照点就从头算
        risk::EquityMarks marks;
        Money fees{}, funding{}; // 这个策略在这个账户上累计的
        Money gas{};             // fees 里有多少是 gas。只有链上的实盘账户才记，见 admin.cpp
        friend bool operator==(const Account& a, const Account& b) {
            return a.strategy_id == b.strategy_id && a.marks.day == b.marks.day &&
                   a.marks.day_start == b.marks.day_start && a.marks.peak == b.marks.peak &&
                   a.fees == b.fees && a.funding == b.funding && a.gas == b.gas;
        }
    };
    std::map<std::uint32_t, Account> accounts;
    std::set<std::uint32_t> disabled; // 停用的策略号
    // 账户 → 品种 → 平不掉的零头。换了策略也要留着，见 oms::AccountConfig::leftovers
    std::map<std::uint32_t, std::map<std::uint32_t, std::int64_t>> leftovers;
};

nlohmann::json to_json(const SavedState& s);
SavedState state_from_json(const nlohmann::json& j); // 不对就抛

SavedState load_state(const std::string& path); // 没有这个文件就是空的
void save_state(const std::string& path, const SavedState& s);

nlohmann::json to_json(const AccountSpec& s);
AccountSpec spec_from_json(const nlohmann::json& j);

} // namespace quant::trader

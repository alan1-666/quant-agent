#pragma once

// 策略线程：同步策略目录、加载模块、预热、等齐同一分钟的线、调用策略、把目标发给核心线程。
//
// 每分钟扫一遍目录（docs/notes/approval.md 的约定）：
//   新的 核对签名和账户，加载，用留着的历史线预热，建账户。没有签名的先在子进程里试编一遍，
//                   编的时候别的策略照常，过一会儿再来看结果（trial_compile.hpp）；加载和每次
//                   调用另外限时，而且排在有签名的后面
//   没了、或者变了   先让核心线程平仓。收到「平完了」的回信，才卸载或者按新的清单加载
//   核对不过        不加载新的一版，告警。已经在跑的那一版不动
//   签名到期        当成降级：记一笔降级，平仓，卸载
//   降级了          本机的降级记录晚于在跑的签名：平仓，卸载，不管清单现在写的是什么
//
// 正在用的账户另外存一份 loaded.json。进程死的时候策略可能还有持仓，重启后目录里却没有它了：
// 没有这份记录，就没人知道这个账户还有仓位要平。

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common.hpp"
#include "config.hpp"
#include "quant/approval/approval.hpp"
#include "quant/wasm/input_log.hpp"
#include "strategy_host.hpp"
#include "trial_compile.hpp"

namespace quant::trader {

// 本机认哪些公钥、有哪些账户。
approval::Policy policy_of(const Config& config);
// 按清单要什么样的账户。K 线周期写在模块里，加载以后由 confirm 填。
AccountSpec spec_of(const approval::Strategy& manifest);
// 模块加载以后再核一遍：声明的品种要和清单一样，账户要配得出来，品种在这台机器上有行情（成员会变的，
// 现在就在名单里的一个都不能少），补的历史够预热。不行就抛异常。
void confirm(const Config& config, AccountSpec& spec, const backtest::StrategyHost& host,
             std::int64_t now);
// 模块的限额。没有签名的要限时：谁能写登记库，谁就能放一个进来，它占着策略线程不放，实盘就收不到线，
// 再久一点看门狗会把整个进程杀掉。有签名的不限：批准的就是这份字节，带着限时在模拟盘上跑过；
// 而限时看的是钟，机器顿一下就可能误停一个实盘策略。
wasm::Limits limits_for(std::int64_t issued_at_ns);

// loaded.json：上次退出时还在用的账户。没有这个文件是空的，读不懂就抛 std::runtime_error。
std::vector<AccountSpec> load_orphans(const std::string& state_dir);

class Strategies {
public:
    using Send = std::function<void(const FromStrategy&)>;
    // boot_ns 是进程启动的时刻，写进输入日志的文件名。send 把消息发给核心线程。
    // alive 在每次调用策略之后调一次：预热可能要跑几秒，看门狗在等心跳。
    Strategies(const Config& config, std::int64_t boot_ns, Events& events,
               std::set<std::uint32_t> disabled, Send send, std::function<void()> alive);
    ~Strategies();

    void on_market(const Stamped& m, std::int64_t now); // Kline、Funding，其余忽略
    void on_core(const core::Msg& msg);                 // StrategyView、平完了的回信
    void on_admin(const core::AdminCmd& cmd, std::int64_t now);
    // 每轮循环调一次：到点扫目录，够齐了就调用策略。返回有没有做事。
    bool step(std::int64_t now);

private:
    struct Bar {
        core::Kline k;
        std::int64_t arrived_ns{}, mono_ns{};
    };
    struct Series {
        std::deque<Bar> bars;                                    // 按开盘时间递增
        std::deque<std::pair<std::int64_t, std::int64_t>> rates; // 已结算的资金费率：时刻、费率
        std::int64_t next_ns = 0;                                // 预测值里说的下一次结算
        std::int64_t due_ns = 0;     // 最近一次到了点的结算，费率可能还没来
        std::int64_t gave_up_ns = 0; // 到这一次为止不再等了
        bool too_late = false;       // 最近这根线来得太晚，已经报过
        bool live = false;           // 来过实时的线，不只是补的历史：核心线程那边也就有盘口了
    };
    enum class State : std::uint8_t {
        Running,
        Stopped,  // 出错了，或者被人停用：模块已经扔掉，账户还在
        Retiring, // 在等核心线程平完仓
    };
    struct Instance {
        AccountSpec spec;
        std::string name, sha256;
        std::vector<std::uint8_t> wasm;
        std::int64_t issued_at_ns = 0, expires_at_ns = 0; // 模拟盘都是 0
        State state = State::Running;
        std::unique_ptr<wasm::InputLogWriter> log;
        std::unique_ptr<backtest::StrategyHost> host;
        std::vector<core::Instrument> feeds;        // 声明的品种里，这台机器有行情的
        std::int64_t created_ns = 0, cursor_ns = 0; // 下一根要处理的线不早于 cursor
        std::int64_t warm_until_ns = 0;             // 收盘不晚于它的线算预热。0：还没开始预热
        std::size_t warm_minutes = 0;
        // 从这一分钟起，给出的目标核心线程可能嫌晚、没有执行。0：没有
        std::int64_t owed_since_ns = 0;
    };

    // 没有签名的模块正在试编的那一个。一次只试一个，占不满机器
    struct Trial {
        std::string name, what;
        std::unique_ptr<TrialCompile> run;
    };
    // 没有签名的模块试过的结果。what 是模块和清单的内容，变了才再试；why 空着表示可以加载
    struct Tried {
        std::string what, why;
    };

    void scan(std::int64_t now);
    bool passed_trial(const std::string& name, const std::string& what,
                      const approval::Strategy& m);
    bool poll_trial(std::int64_t now);
    void consider(const std::string& name, std::int64_t now);
    bool demoted_since(std::uint32_t strategy, std::int64_t issued_ns) const;
    void adopt_orphan(const AccountSpec& spec, std::int64_t now);
    void retire(Instance& s, std::int64_t now, const std::string& why);
    void load_module(Instance& s, std::int64_t now) const;
    void open_module(Instance& s, std::int64_t now);
    void close_module(Instance& s);
    void trap(Instance& s, std::int64_t now, const std::string& why);
    bool turn(Instance& s, std::int64_t now);
    bool pump(Instance& s, std::int64_t now);
    std::int64_t next_bar(const Instance& s, const core::Instrument& i);
    const Bar* bar_at(const Instance& s, const core::Instrument& i, std::int64_t open_time);
    bool wait_for_funding(const Instance& s, std::int64_t open_time, std::int64_t first_arrival,
                          std::int64_t now);
    void run(Instance& s, std::int64_t open_time, std::int64_t now);
    void caught_up(Instance& s, std::int64_t now);
    void status(std::uint32_t strategy, core::StrategyStatus::State state, std::int64_t now,
                const AccountSpec* spec = nullptr);
    void save_loaded() const;
    void reject(const std::string& name, std::int64_t now, const std::string& why);

    const Config& config_;
    std::int64_t boot_ns_;
    Events& events_;
    approval::Policy policy_;
    std::set<std::uint32_t> disabled_;
    Send send_;
    std::function<void()> alive_;
    std::map<std::uint32_t, Series> series_;
    std::map<std::uint32_t, Instance> running_;                         // 策略号 →
    std::map<std::pair<std::uint32_t, std::uint32_t>, double> weights_; // (策略, 品种) → 持仓比例
    std::vector<AccountSpec> orphans_;            // 上次退出时还在用、这次目录里还没见到的账户
    std::map<std::string, std::string> rejected_; // 目录名 → 上次为什么不收，同样的原因只告警一次
    std::optional<Trial> trial_;
    std::map<std::string, Tried> tried_; // 目录名 →
    std::set<std::uint32_t> waiting_;    // 这一遍扫描里还在等试编结果的策略
    std::int64_t next_scan_ns_ = 0;
    std::uint32_t last_turn_ = 0; // 没有签名的轮到哪个了
};

} // namespace quant::trader

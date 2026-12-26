#include "strategies.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "quant/core/clock.hpp"
#include "quant/wasm/strategy_module.hpp"
#include "state.hpp"

namespace quant::trader {

using namespace core;
using nlohmann::json;

namespace {
constexpr const char* kThread = "strategy";
constexpr std::int64_t kHistoryWaitNs = 120 * kSecondNs; // 补的线最多等这么久
// 结算的费率最多等这么久。要小于一分钟：1 分钟线的策略，目标再晚核心线程就不收了
constexpr std::int64_t kFundingWaitNs = 45 * kSecondNs;
// 一个策略连着跑了这么久，就轮到别的。预热要调用几十万次，不轮流的话，别的策略这期间都收不到线
constexpr std::int64_t kTurnNs = kSecondNs / 20;
// 没有签名的模块，加载一次、调用一次各自最多占这么久。正常的策略一次几微秒；老老实实把指令数额度
// 用满，M5 上要 0.08 秒，慢几倍的机器也够。加上编译最多的 2 秒，还不到看门狗要的 5 秒
constexpr std::uint32_t kCallMs = 500;

std::string scope_of(std::uint32_t strategy) {
    return scope_name(AdminCmd::Scope::Strategy, strategy);
}
std::string loaded_path(const std::string& state_dir) {
    return state_dir + "/loaded.json";
}
} // namespace

approval::Policy policy_of(const Config& config) {
    approval::Policy p;
    p.public_keys = config.public_keys;
    for (const auto& [id, a] : config.accounts)
        p.accounts[id] = a.mode;
    return p;
}

AccountSpec spec_of(const approval::Strategy& m) {
    return {.strategy_id = m.strategy_id,
            .account_id = m.account_id,
            .capital = m.capital,
            .leverage_bp = m.leverage_bp,
            .bar_minutes = 0,
            .instruments = m.instruments};
}

void confirm(const Config& config, AccountSpec& spec, const backtest::StrategyHost& host,
             std::int64_t now) {
    auto listed = spec.instruments, declared = host.spec().instruments;
    std::ranges::sort(listed);
    std::ranges::sort(declared);
    if (listed != declared)
        throw std::invalid_argument("清单里的品种和模块自己声明的不一致");
    // 分红、拆股的表隔几天就要更新一次，除息前后的单子交易所也不全收，这些还没接（计划里的 S4.3）。
    // 放行的话，拆股那天就是拿着旧股数算新价格
    for (const auto& i : host.instruments())
        if (!i.market.empty())
            throw std::invalid_argument("交易进程还不能跑股票合约：" + std::to_string(i.id) + " " +
                                        i.symbol);
    spec.bar_minutes = host.spec().bar_minutes;
    spec.instruments = host.spec().instruments;
    // 在这里先配一遍：配不出来的，不能等到核心线程上才发现
    oms::Desk({make_account(config, spec)});

    const VenueSettings& venue = config.venue_of(spec.account_id);
    const std::string where = " " + std::string(to_string(venue.venue)) + " ";
    std::string missing, current; // 没列出来的；其中现在就在名单里的
    const std::size_t traded = std::ranges::count_if(host.instruments(), [&](const Instrument& i) {
        if (std::ranges::find(venue.instruments, i.id) != venue.instruments.end())
            return true;
        missing += " " + std::to_string(i.id);
        if (!i.members.empty() && i.next_listed(now) == now)
            current += " " + std::to_string(i.id);
        return false;
    });
    // 成员会变的策略声明的是历次名单的合集，里面有早就下架的。没列出的当作没有行情，它自己会跳过
    if (!missing.empty() && (!host.spec().rolling || traded == 0))
        throw std::invalid_argument("配置里" + where + "的 instruments 没有这些品种，收不到行情：" +
                                    missing.substr(1));
    // 现在就在名单里的不能漏：回测有它、这里没有，选出来的就不是同一个组合。重选名单以后最容易忘
    if (host.spec().rolling && !current.empty())
        throw std::invalid_argument("这些品种现在就在名单里，配置里" + where +
                                    "的 instruments 却没有：" + current.substr(1));
    // 历史不够的策略一次都不会被调用，要一直等到攒够。而进程隔几天就会重启，又从头攒
    const std::int64_t need = std::int64_t{host.spec().warmup_bars} * spec.bar_minutes;
    if (need > venue.history_minutes)
        throw std::invalid_argument("预热要 " + std::to_string(need) + " 分钟的历史，配置里" +
                                    where + "的 history_minutes 只有 " +
                                    std::to_string(venue.history_minutes));
}

wasm::Limits limits_for(std::int64_t issued_at_ns) {
    return {.wall_ms = issued_at_ns > 0 ? 0 : kCallMs};
}

std::vector<AccountSpec> load_orphans(const std::string& state_dir) {
    const std::string path = loaded_path(state_dir);
    std::vector<AccountSpec> out;
    if (!std::filesystem::exists(path))
        return out;
    try {
        for (const auto& j : json::parse(read_all(path)))
            out.push_back(spec_from_json(j));
    } catch (const std::exception& e) {
        throw std::runtime_error(path + " 读不懂。它记着哪些账户可能还有持仓，先人工检查：" +
                                 e.what());
    }
    return out;
}

Strategies::Strategies(const Config& config, std::int64_t boot_ns, Events& events,
                       std::set<std::uint32_t> disabled, Send send, std::function<void()> alive)
    : config_(config), boot_ns_(boot_ns), events_(events), policy_(policy_of(config)),
      disabled_(std::move(disabled)), send_(std::move(send)), alive_(std::move(alive)),
      orphans_(load_orphans(config_.state_dir)) {
    std::filesystem::create_directories(config_.state_dir + "/inputs");
}

Strategies::~Strategies() = default;

// ---- 发给核心线程 ----

void Strategies::status(std::uint32_t strategy, StrategyStatus::State state, std::int64_t now,
                        const AccountSpec* spec) {
    // 队列里只能放定长的东西，所以传指针，由核心线程释放
    send_({.msg = StrategyStatus{.ts = now, .strategy_id = strategy, .state = state},
           .mono_ns = 0,
           .spec = spec ? new AccountSpec(*spec) : nullptr});
}

void Strategies::save_loaded() const {
    json list = json::array();
    for (const auto& [id, s] : running_)
        list.push_back(to_json(s.spec));
    for (const auto& s : orphans_)
        list.push_back(to_json(s));
    try {
        write_atomically(loaded_path(config_.state_dir), list.dump(2) + "\n");
    } catch (const std::exception& e) {
        fatal(kThread, e.what()); // 记不下来就不能开新账户：万一这时死了，仓位没人管
    }
}

// ---- 同步目录 ----

void Strategies::reject(const std::string& name, std::int64_t now, const std::string& why) {
    if (auto [it, first] = rejected_.try_emplace(name, why); !first) {
        if (it->second == why)
            return;
        it->second = why;
    }
    events_.add(kThread, {.ts = now,
                          .kind = "strategy_rejected",
                          .scope = "strategy:" + name,
                          .detail = {{"why", why}}});
}

// 读不准的时候算「没有」：新的一版 load 已经拒绝并告警了，在跑的不能因为目录里多了一个看不懂的
// 文件，就全部平掉。
bool Strategies::demoted_since(std::uint32_t strategy, std::int64_t issued_ns) const {
    try {
        return issued_ns <= approval::last_demotion(config_.strategies_dir, strategy);
    } catch (const approval::Rejected&) {
        return false;
    }
}

void Strategies::scan(std::int64_t now) {
    std::vector<std::string> names;
    try {
        names = approval::list(config_.strategies_dir);
    } catch (const std::exception& e) {
        // 整个目录读不了，不等于策略都下线了。什么都不动，等下一分钟
        reject("*", now, std::string("读不了策略目录：") + e.what());
        return;
    }
    rejected_.erase("*");
    waiting_.clear();
    std::erase_if(tried_,
                  [&](const auto& t) { return std::ranges::find(names, t.first) == names.end(); });
    std::erase_if(rejected_, [&](const auto& r) {
        return !r.first.starts_with("account:") && std::ranges::find(names, r.first) == names.end();
    });
    for (auto& [id, s] : running_) {
        if (s.state == State::Retiring)
            continue;
        if (std::ranges::find(names, s.name) == names.end())
            retire(s, now, "目录没有了");
    }
    // 上次退出时还在用的账户，要么由同一个策略接着跑，要么建回来平仓下线。先看清单，再看实际
    // 装没装上：清单说接着跑、模块却装不上的，在第二遍处理。
    auto continues = [&](const AccountSpec& o) {
        try {
            const auto m =
                approval::load(config_.strategies_dir, std::to_string(o.strategy_id), policy_, now);
            return m.account_id == o.account_id;
        } catch (const std::exception&) {
            return false; // consider 会把原因报出来
        }
    };
    for (const auto& o : std::exchange(orphans_, {}))
        if (continues(o))
            orphans_.push_back(o);
        else
            adopt_orphan(o, now);
    for (const auto& name : names) {
        consider(name, now);
        alive_(); // 目录里策略再多，读和编的时间也不能累加到同一次心跳里
    }
    // 过没过期，要等上面重新读过一遍才知道：续签可能就是这一分钟里同步过来的。拿旧的判，
    // 会平掉一个刚批准的策略，还把新签名一起作废
    for (auto& [id, s] : running_)
        if (s.state != State::Retiring && s.expires_at_ns > 0 && now >= s.expires_at_ns) {
            try {
                approval::record_demotion(config_.strategies_dir, id, now);
            } catch (const std::exception& e) {
                // 过期的签名本来就用不了，记不下来不影响安全，但要让人知道
                events_.add(kThread, {.ts = now,
                                      .kind = "demotion_not_recorded",
                                      .scope = scope_of(id),
                                      .detail = {{"why", e.what()}}});
            }
            retire(s, now, "签名过期");
        }
    // 在跑的实盘策略被降级了。只看新清单不行：降级后的清单可能根本过不了核对（写的是模拟盘，
    // 账户却在本机配置成了实盘），核对不过时在跑的那一版是不动的，就会一直给真账户下单
    for (auto& [id, s] : running_)
        if (s.state != State::Retiring && s.issued_at_ns > 0 && demoted_since(id, s.issued_at_ns))
            retire(s, now, "已经降级，在跑的签名作废了");
    for (const auto& o : std::exchange(orphans_, {}))
        if (waiting_.contains(o.strategy_id))
            orphans_.push_back(o); // 还不知道装不装得上，先不平仓
        else
            adopt_orphan(o, now);
}

// 没有签名的模块能不能在本进程里编。可以返回 true，不行就抛，还不知道返回 false。
bool Strategies::passed_trial(const std::string& name, const std::string& what,
                              const approval::Strategy& m) {
    if (auto it = tried_.find(name); it != tried_.end() && it->second.what == what) {
        if (!it->second.why.empty())
            throw std::invalid_argument(it->second.why);
        return true;
    }
    waiting_.insert(m.strategy_id);
    if (!trial_)
        trial_ = Trial{name, what, std::make_unique<TrialCompile>(config_.program, m.wasm)};
    return false;
}

// 返回有没有在等的或者刚出结果的。
bool Strategies::poll_trial(std::int64_t now) {
    if (!trial_)
        return false;
    try {
        const auto why = trial_->run->result();
        if (!why) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }
        tried_[trial_->name] = {trial_->what, *why};
        next_scan_ns_ = 0; // 马上按结果加载，再轮到下一个
    } catch (const std::exception& e) {
        reject(trial_->name, now, e.what()); // 不是模块的错，不记结果，下一次扫描再试
    }
    trial_.reset();
    return true;
}

void Strategies::adopt_orphan(const AccountSpec& spec, std::int64_t now) {
    if (running_.contains(spec.strategy_id)) { // 上一个还没平完，下一分钟再来
        orphans_.push_back(spec);
        return;
    }
    try {
        make_account(config_, spec);
    } catch (const std::exception& e) {
        if (rejected_.try_emplace("account:" + std::to_string(spec.account_id), e.what()).second)
            events_.add(kThread, {.ts = now,
                                  .kind = "orphan_account",
                                  .scope = scope_name(AdminCmd::Scope::Account, spec.account_id),
                                  .detail = {{"why", e.what()}}});
        orphans_.push_back(spec); // 记录留着，等人处理
        return;
    }
    Instance s;
    s.spec = spec;
    s.name = std::to_string(spec.strategy_id);
    Instance& placed = running_.emplace(spec.strategy_id, std::move(s)).first->second;
    status(spec.strategy_id, StrategyStatus::State::Loaded, now, &spec);
    retire(placed, now, "进程重启后，目录里没有能接着跑的这个策略");
}

void Strategies::consider(const std::string& name, std::int64_t now) {
    try {
        approval::Strategy m = approval::load(config_.strategies_dir, name, policy_, now);
        AccountSpec spec = spec_of(m);
        // 不用比模式：一个账户是模拟还是实盘由本机配置定死，清单和它对不上，上面 load 就不收
        if (auto it = running_.find(m.strategy_id); it != running_.end()) {
            Instance& s = it->second;
            if (s.state == State::Retiring)
                return; // 平完了再说
            spec.bar_minutes = s.spec.bar_minutes;
            std::ranges::sort(spec.instruments);
            auto same = s.spec.instruments;
            std::ranges::sort(same);
            const AccountSpec now_running{.strategy_id = s.spec.strategy_id,
                                          .account_id = s.spec.account_id,
                                          .capital = s.spec.capital,
                                          .leverage_bp = s.spec.leverage_bp,
                                          .bar_minutes = s.spec.bar_minutes,
                                          .instruments = same};
            if (spec == now_running && m.sha256 == s.sha256) { // 只是续签
                s.issued_at_ns = m.issued_at_ns;
                s.expires_at_ns = m.expires_at_ns;
            } else
                retire(s, now, "清单变了，平仓以后按新的加载");
            rejected_.erase(name);
            return;
        }
        for (const auto& [id, s] : running_)
            if (s.spec.account_id == m.account_id && s.state == State::Retiring)
                return; // 正在让出来
            else if (s.spec.account_id == m.account_id)
                throw std::invalid_argument("账户 " + std::to_string(m.account_id) +
                                            " 已经被策略 " + std::to_string(id) + " 占用");

        // 有签名的不试编：批准的就是这份字节，而且先在模拟盘跑过。实盘的加载也就不依赖拉得起子进程
        const bool trusted = m.issued_at_ns > 0;
        const std::string what = m.sha256 + to_json(spec).dump();
        if (!trusted && !passed_trial(name, what, m))
            return;

        Instance s;
        s.spec = std::move(spec);
        s.name = name;
        s.sha256 = m.sha256;
        s.wasm = std::move(m.wasm);
        s.issued_at_ns = m.issued_at_ns;
        s.expires_at_ns = m.expires_at_ns;
        try {
            load_module(s, now);
        } catch (const std::exception& e) {
            if (!trusted) // 内容没变，结果也不会变，下一分钟不用再编一遍
                tried_[name].why = e.what();
            throw;
        }
        open_module(s, now);
        if (disabled_.contains(m.strategy_id)) { // 上次退出时就是停用的
            close_module(s);
            s.state = State::Stopped;
        }
        Instance& placed = running_.emplace(m.strategy_id, std::move(s)).first->second;
        std::erase_if(orphans_, [&](const AccountSpec& o) {
            return o.strategy_id == placed.spec.strategy_id &&
                   o.account_id == placed.spec.account_id;
        });
        save_loaded();
        status(placed.spec.strategy_id, StrategyStatus::State::Loaded, now, &placed.spec);
        rejected_.erase(name);
        events_.add(kThread, {.ts = now,
                              .kind = "strategy_loaded",
                              .scope = scope_of(placed.spec.strategy_id),
                              .detail = {{"account_id", placed.spec.account_id},
                                         {"mode", policy_.accounts.at(placed.spec.account_id) ==
                                                          approval::Mode::Live
                                                      ? "live"
                                                      : "paper"},
                                         {"sha256", placed.sha256},
                                         {"disabled", placed.state == State::Stopped}}});
    } catch (const std::exception& e) {
        reject(name, now, e.what());
    }
}

void Strategies::retire(Instance& s, std::int64_t now, const std::string& why) {
    s.state = State::Retiring;
    close_module(s);
    status(s.spec.strategy_id, StrategyStatus::State::Unloaded, now);
    save_loaded();
    events_.add(kThread, {.ts = now,
                          .kind = "strategy_retiring",
                          .scope = scope_of(s.spec.strategy_id),
                          .detail = {{"why", why}}});
}

// ---- 模块的一生 ----

void Strategies::load_module(Instance& s, std::int64_t now) const {
    s.host = std::make_unique<backtest::StrategyHost>(s.wasm, config_.refdata,
                                                      limits_for(s.issued_at_ns));
    confirm(config_, s.spec, *s.host, now);
    const auto& traded = config_.venue_of(s.spec.account_id).instruments;
    s.feeds = s.host->instruments();
    std::erase_if(s.feeds, [&](const Instrument& i) {
        return std::ranges::find(traded, i.id) == traded.end();
    });
}

// 核对过了才开输入日志：装不上的不留文件。
void Strategies::open_module(Instance& s, std::int64_t now) {
    // 每次启动一个文件，和 core-<启动时刻>.rec 对得上；这次启动里停用又启用的，接着写同一个。
    // 不能一直写一个：打开时要从头核对，而每次重启都要重新预热、再写几十 MB 到一 GB，次数多了，
    // 光核对就超过看门狗的时限，进程再也起不来。一直在写的文件，清理程序也不会删
    s.log = std::make_unique<wasm::InputLogWriter>(config_.state_dir + "/inputs/" + s.name + "-" +
                                                       s.sha256.substr(0, 12) + "-" +
                                                       std::to_string(boot_ns_) + ".log",
                                                   s.spec.strategy_id, s.wasm);
    s.host->set_input_log(s.log.get());
    s.created_ns = now;
    s.cursor_ns = s.warm_until_ns = s.owed_since_ns = 0;
    s.warm_minutes = 0;
}

void Strategies::close_module(Instance& s) {
    s.host.reset(); // 它拿着 log 的指针，先扔它
    s.log.reset();
}

void Strategies::trap(Instance& s, std::int64_t now, const std::string& why) {
    s.state = State::Stopped;
    close_module(s);
    status(s.spec.strategy_id, StrategyStatus::State::Trapped, now);
    events_.add(kThread, {.ts = now,
                          .kind = "strategy_trapped",
                          .scope = scope_of(s.spec.strategy_id),
                          .detail = {{"why", why}}});
}

void Strategies::on_admin(const AdminCmd& cmd, std::int64_t now) {
    if (cmd.scope != AdminCmd::Scope::Strategy)
        return;
    const bool enable = cmd.kind == AdminCmd::Kind::EnableStrategy;
    if (!enable && cmd.kind != AdminCmd::Kind::DisableStrategy)
        return;
    if (enable)
        disabled_.erase(cmd.scope_id);
    else
        disabled_.insert(cmd.scope_id);
    auto it = running_.find(cmd.scope_id);
    if (it == running_.end() || it->second.state == State::Retiring)
        return;
    Instance& s = it->second;
    if (!enable) {
        s.state = State::Stopped;
        close_module(s); // 核心线程那边负责平仓
    } else if (s.state == State::Stopped) {
        // 重新来一个实例再预热。接着用旧的不行：它以为自己的仓位还在，可能很久都不再发目标
        try {
            load_module(s, now);
            open_module(s, now);
            s.state = State::Running;
            status(s.spec.strategy_id, StrategyStatus::State::Loaded, now);
        } catch (const std::exception& e) {
            trap(s, now, e.what());
        }
    }
}

void Strategies::on_core(const Msg& msg) {
    if (auto* v = std::get_if<StrategyView>(&msg)) {
        weights_[{v->strategy_id, v->instrument_id}] = v->position_weight;
        return;
    }
    auto* st = std::get_if<StrategyStatus>(&msg);
    if (!st || st->state != StrategyStatus::State::Unloaded)
        return;
    running_.erase(st->strategy_id);
    std::erase_if(weights_, [&](const auto& w) { return w.first.first == st->strategy_id; });
    save_loaded();
    events_.add(kThread,
                {.ts = st->ts, .kind = "strategy_unloaded", .scope = scope_of(st->strategy_id)});
    next_scan_ns_ = 0; // 可能就是在等它让出账户
}

// ---- 行情 ----

void Strategies::on_market(const Stamped& m, std::int64_t now) {
    if (auto* k = std::get_if<Kline>(&m.msg)) {
        Series& s = series_[k->instrument_id];
        if (!s.bars.empty() && k->open_time_ns <= s.bars.back().k.open_time_ns) {
            // 网关保证严格递增。没做到就是它的错，用了会让策略看到错乱的时间
            events_.add(kThread, {.ts = now,
                                  .kind = "bar_out_of_order",
                                  .scope = "instrument:" + std::to_string(k->instrument_id),
                                  .detail = {{"open_time_ns", k->open_time_ns}}});
            return;
        }
        // 等过了、已经不带它算过那一分钟了。策略看到的和回测会不一样，要让人知道
        bool too_late = false;
        std::int64_t keep_from = k->open_time_ns - config_.history_minutes * kMinuteNs;
        for (const auto& [id, r] : running_) {
            const auto i = std::ranges::find(r.feeds, k->instrument_id, &Instrument::id);
            if (r.state != State::Running || r.cursor_ns == 0 || i == r.feeds.end())
                continue;
            // 名单外的本来就不给它看，晚到没有关系
            too_late |= k->open_time_ns < r.cursor_ns && r.host->listed(*i, k->open_time_ns);
            keep_from = std::min(keep_from, r.cursor_ns); // 断线很久，补的比要留的还多
        }
        if (too_late && !s.too_late) // 连着好几根都晚，只说一次
            events_.add(kThread, {.ts = now,
                                  .kind = "bar_too_late",
                                  .scope = "instrument:" + std::to_string(k->instrument_id),
                                  .detail = {{"open_time_ns", k->open_time_ns}}});
        s.too_late = too_late;
        s.bars.push_back({*k, now, m.mono_ns});
        s.live |= k->backfill == 0;
        while (s.bars.front().k.open_time_ns < keep_from)
            s.bars.pop_front();
    } else if (auto* f = std::get_if<Funding>(&m.msg); f && !f->settled) {
        Series& s = series_[f->instrument_id];
        if (f->next_ns > 0 && f->next_ns != s.next_ns) {
            // 一到点，预测值就换成再下一次的，而这一次的结果还没来，要记着等。
            // 没到点就变了，是交易所改了时间。到没到点要看交易所的钟，本机的可能慢几秒；
            // 有的场所不给时间，只能看本机的
            if (s.next_ns > 0 && std::max(f->exch_ts, f->recv_ts) >= s.next_ns - kSecondNs)
                s.due_ns = s.next_ns;
            s.next_ns = f->next_ns;
        }
    } else if (f) { // 刚结算的，和启动时补的历史。补的那些网关先从旧到新发完，再开始补线
        auto& rates = series_[f->instrument_id].rates;
        if (rates.empty() || f->next_ns > rates.back().first)
            rates.emplace_back(f->next_ns, f->rate);
        // 最早的一条要留着：它管到下一次结算为止
        while (rates.size() > 1 && rates[1].first < now - config_.history_minutes * kMinuteNs)
            rates.pop_front();
    }
}

// ---- 调用策略 ----

bool Strategies::step(std::int64_t now) {
    bool worked = false;
    if (poll_trial(now))
        worked = true;
    if (now >= next_scan_ns_) {
        next_scan_ns_ = now + kMinuteNs;
        scan(now);
        worked = true;
    }
    // 没有新的线时也要看一眼：在等的那根可能等够时间了
    bool ran = false;
    for (auto& [id, s] : running_)
        if (s.issued_at_ns > 0)
            ran |= turn(s, now);
    // 没有签名的，要等有签名的都没活了才轮到，而且一轮只跑一个。它们一次调用最多能占半秒，几个加在
    // 一起，实盘的线就不止晚半秒了
    for (std::size_t k = 0; k < running_.size() && !ran; ++k) {
        auto next = running_.upper_bound(last_turn_);
        if (next == running_.end())
            next = running_.begin();
        last_turn_ = next->first;
        if (next->second.issued_at_ns == 0)
            ran = turn(next->second, now);
    }
    return worked || ran;
}

// 返回有没有调用过它。有活就至少调用一次；时间到了还没跑完的，下一轮接着。
bool Strategies::turn(Instance& s, std::int64_t now) {
    bool ran = false;
    const std::int64_t until = mono_now_ns() + kTurnNs;
    while (s.state == State::Running && (!ran || mono_now_ns() < until) && pump(s, now))
        ran = true;
    if (s.state == State::Running && s.owed_since_ns > 0 && now - s.cursor_ns < 2 * kMinuteNs)
        caught_up(s, now);
    return ran;
}

// 找下一分钟，够齐了就调用。返回有没有调用。约定和 apps/backtest/engine.cpp 一样：
//   某个品种这一分钟没有线，就不放进去，别的照常；全都没有的分钟跳过。
// 不同的是回测知道「没有」，这里只能等：一根线到了以后，再等 bar_wait 别的品种还没来，就当它没有。
// 断线后补的线，各个品种补完的先后能差很多，等得更久。
// 不在名单里的品种只当没有线：不等它，也不为它多调用一次。回测的行情里本来就没有那一段。
bool Strategies::pump(Instance& s, std::int64_t now) {
    const auto& instruments = s.feeds;
    if (s.warm_until_ns == 0) {
        // 刚启动，网关还在补历史线。补到最近一两分钟才算补完；已经离开名单的，补到它离开就够
        const std::int64_t recent = now - now % kMinuteNs - 2 * kMinuteNs;
        const std::int64_t first =
            std::min(recent, now - config_.venue_of(s.spec.account_id).history_minutes * kMinuteNs);
        const bool caught_up = std::ranges::all_of(instruments, [&](const Instrument& i) {
            const auto& bars = series_[i.id].bars;
            const std::int64_t from = bars.empty() ? first : bars.back().k.open_time_ns + kMinuteNs;
            return s.host->next_listed(i, from) > recent;
        });
        if (!caught_up && now - s.created_ns < kHistoryWaitNs)
            return false;
        s.warm_until_ns = now - now % kMinuteNs;
    }
    std::int64_t open_time = INT64_MAX, first_arrival = INT64_MAX;
    for (const auto& i : instruments)
        open_time = std::min(open_time, next_bar(s, i));
    if (open_time == INT64_MAX)
        return false;
    bool complete = true, backfill = false;
    for (const auto& i : instruments) {
        if (const Bar* b = bar_at(s, i, open_time)) {
            first_arrival = std::min(first_arrival, b->arrived_ns);
            backfill |= b->k.backfill != 0;
        } else if (s.host->listed(i, open_time)) { // 已经有更晚的线，就是真的缺这一根，不用等
            const auto& bars = series_[i.id].bars;
            complete &= !bars.empty() && bars.back().k.open_time_ns > open_time;
        }
    }
    if (!complete && now < first_arrival + (backfill ? kHistoryWaitNs : config_.bar_wait_ns))
        return false;
    if (wait_for_funding(s, open_time, first_arrival, now))
        return false;
    run(s, open_time, now);
    return true;
}

// 下一根要给策略看的线的开盘时刻，没有是 INT64_MAX。不在名单里的几个月按段跳过去，不逐根看。
std::int64_t Strategies::next_bar(const Instance& s, const Instrument& i) {
    const auto& bars = series_[i.id].bars;
    for (std::int64_t at = s.cursor_ns;;) {
        at = s.host->next_listed(i, at);
        auto it =
            std::ranges::lower_bound(bars, at, {}, [](const Bar& b) { return b.k.open_time_ns; });
        if (it == bars.end())
            return INT64_MAX;
        at = it->k.open_time_ns;
        if (s.host->listed(i, at))
            return at;
    }
}

// 这个品种在这一分钟的线。没有，或者那时候它不在名单里，是空指针。
const Strategies::Bar* Strategies::bar_at(const Instance& s, const Instrument& i,
                                          std::int64_t open_time) {
    const auto& bars = series_[i.id].bars;
    auto it = std::ranges::lower_bound(bars, open_time, {},
                                       [](const Bar& b) { return b.k.open_time_ns; });
    const bool there = it != bars.end() && it->k.open_time_ns == open_time;
    return there && s.host->listed(i, open_time) ? &*it : nullptr;
}

// 收盘正好在结算时刻（或之后）的线，要带上刚结的费率，回测就是这么算的。可是交易所的结算结果要过
// 几秒才查得到，比线晚。返回还要不要等。
bool Strategies::wait_for_funding(const Instance& s, std::int64_t open_time,
                                  std::int64_t first_arrival, std::int64_t now) {
    const std::int64_t close = open_time + kMinuteNs;
    for (const auto& i : s.feeds) {
        Series& x = series_[i.id];
        const std::int64_t due = x.next_ns > 0 && close >= x.next_ns ? x.next_ns : x.due_ns;
        const std::int64_t known =
            std::max(x.gave_up_ns, x.rates.empty() ? 0 : x.rates.back().first);
        if (due <= known || close < due || !bar_at(s, i, open_time))
            continue;
        if (now < first_arrival + kFundingWaitNs)
            return true;
        x.gave_up_ns = due;
        events_.add(kThread, {.ts = now,
                              .kind = "funding_late",
                              .scope = "instrument:" + std::to_string(i.id),
                              .detail = {{"due_ns", due},
                                         {"why", "等不到这次结算的费率，先用上一次的调用策略"}}});
    }
    return false;
}

// 断线期间的线都补完了。那时候的目标核心线程嫌晚没有执行，而策略不会再说一遍，
// 所以告诉它：可以按最后一次说的来了。
void Strategies::caught_up(Instance& s, std::int64_t now) {
    status(s.spec.strategy_id, StrategyStatus::State::Loaded, now);
    if (now - s.owed_since_ns > s.spec.bar_minutes * kMinuteNs)
        events_.add(kThread, {.ts = now,
                              .kind = "strategy_caught_up",
                              .scope = scope_of(s.spec.strategy_id),
                              .detail = {{"late_since_ns", s.owed_since_ns},
                                         {"why", "补回来的线给出的目标太晚，没有逐个执行，"
                                                 "现在按最后一次说的调整"}}});
    s.owed_since_ns = 0;
}

void Strategies::run(Instance& s, std::int64_t open_time, std::int64_t now) {
    const std::int64_t close = open_time + kMinuteNs;
    s.cursor_ns = close;
    // 断线后补回来的线不算预热：策略给的目标虽然晚了，也是它现在要的样子，照样发给核心线程
    const bool warmup = close <= s.warm_until_ns;
    if (warmup)
        ++s.warm_minutes;
    else if (s.warm_minutes != SIZE_MAX) {
        const std::size_t need = std::size_t{s.host->spec().warmup_bars} * s.spec.bar_minutes;
        if (s.warm_minutes < need)
            events_.add(kThread,
                        {.ts = now,
                         .kind = "short_history",
                         .scope = scope_of(s.spec.strategy_id),
                         .detail = {{"need_minutes", need}, {"have_minutes", s.warm_minutes}}});
        s.warm_minutes = SIZE_MAX; // 只说一次
    }
    std::int64_t mono = 0;
    try {
        s.host->begin(open_time);
        const auto& instruments = s.host->instruments();
        for (std::size_t k = 0; k < instruments.size(); ++k) {
            const std::uint32_t id = instruments[k].id;
            const Series& series = series_[id];
            const Bar* bar = bar_at(s, instruments[k], open_time);
            if (!bar)
                continue;
            const Kline& b = bar->k;
            mono = std::max(mono, bar->mono_ns);
            // 收盘时刻（含）之前最近一次结算的费率
            auto next = std::ranges::upper_bound(series.rates, close, {},
                                                 [](const auto& r) { return r.first; });
            const std::int64_t rate = next == series.rates.begin() ? 0 : std::prev(next)->second;
            auto w = weights_.find({s.spec.strategy_id, id});
            s.host->add(k, {b.open, b.high, b.low, b.close,
                            to_double(b.volume, instruments[k].qty_exp), rate,
                            w == weights_.end() ? 0.0 : w->second});
        }
        // 核心线程没有它价格的品种不能发目标：一直等不到，整组都作废，而且作废的会并进下一组，从此
        // 一组都执行不了。只看有没有线不够：下架以后交易所的历史接口可能照样给平线，盘口却再也没有
        auto quoted = [&](std::uint32_t id) {
            const Series& x = series_[id];
            return x.live && x.bars.back().k.open_time_ns >= open_time - kMinuteNs;
        };
        // 还在名单里的也可能已经下架，只是名单还没重写。策略归零时会带上它，没有仓位就不用发
        auto idle = [&](const Instrument& i, double weight) {
            auto w = weights_.find({s.spec.strategy_id, i.id});
            return s.host->spec().rolling && !i.members.empty() && !series_[i.id].live &&
                   weight == 0 && (w == weights_.end() || w->second == 0);
        };
        // 没列进配置的，SDK 只许给它 0，意思就是没有仓位，去掉就行。不是 0 的不能去掉了事：
        // 一买一卖只做了一边，停下来让人看
        std::vector<wasm::Target> targets;
        for (const auto& t : s.host->run(close, warmup, [](std::uint32_t) { return true; }))
            if (auto i = std::ranges::find(s.feeds, t.instrument_id, &Instrument::id);
                i != s.feeds.end()) {
                if (s.host->listed(*i, close) ? !idle(*i, t.weight) : quoted(i->id))
                    targets.push_back(t);
            } else if (t.weight != 0)
                throw wasm::StrategyError("给品种 " + std::to_string(t.instrument_id) +
                                          " 设了目标，但它不在配置的 instruments 里，没有行情");
        alive_();
        if (warmup)
            return; // 预热是补状态，不是要按那时候的目标下单
        // 不在名单里、却还有仓位的，补一个 0。离开的那一刻进程没开着，或者换了名单才重启，那个 0
        // 就在预热里扔掉了，策略也不会再提到它。每次都看，不只第一次：第一次的时候，账户可能还没
        // 接管完，仓位是多少都不知道
        for (const auto& i : s.feeds) {
            auto w = weights_.find({s.spec.strategy_id, i.id});
            if (!s.host->listed(i, close) && w != weights_.end() && w->second != 0 &&
                quoted(i.id) &&
                std::ranges::find(targets, i.id, &wasm::Target::instrument_id) == targets.end())
                targets.push_back({i.id, 0.0});
        }
        // 核心线程超过一根 K 线的周期就不收。两边看的时钟差一点，所以过了一半就先记着
        if (!targets.empty() && s.owed_since_ns == 0 &&
            now - close > s.spec.bar_minutes * kMinuteNs / 2)
            s.owed_since_ns = close;
        for (std::uint32_t i = 0; i < targets.size(); ++i)
            send_({.msg = TargetWeight{.bar_close_ns = close,
                                       .strategy_id = s.spec.strategy_id,
                                       .instrument_id = targets[i].instrument_id,
                                       .index = i,
                                       .n = static_cast<std::uint32_t>(targets.size()),
                                       .weight = targets[i].weight},
                   .mono_ns = now - close > kMinuteNs ? 0 : mono,
                   .spec = nullptr});
    } catch (const std::exception& e) {
        // 模块出错、输出不合法、输入日志写不进去，都停掉这个策略，不影响别的
        trap(s, now, e.what());
    }
}

} // namespace quant::trader

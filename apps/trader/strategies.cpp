#include "strategies.hpp"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <stdexcept>

#include "quant/wasm/strategy_module.hpp"
#include "state.hpp"

namespace quant::trader {

using namespace core;
using nlohmann::json;

namespace {
constexpr const char* kThread = "strategy";
constexpr std::int64_t kHistoryWaitNs = 120 * kSecondNs; // 历史线最多等这么久

std::string scope_of(std::uint32_t strategy) {
    return scope_name(AdminCmd::Scope::Strategy, strategy);
}
} // namespace

Strategies::Strategies(const Config& config, Events& events, std::set<std::uint32_t> disabled,
                       Send send, std::function<void()> alive)
    : config_(config), events_(events), disabled_(std::move(disabled)), send_(std::move(send)),
      alive_(std::move(alive)) {
    policy_.public_keys = config.public_keys;
    for (const auto& [id, a] : config.accounts)
        policy_.accounts[id] = a.mode;
    std::filesystem::create_directories(config_.state_dir + "/inputs");
    if (std::filesystem::exists(loaded_path())) {
        try {
            for (const auto& j : json::parse(read_all(loaded_path())))
                orphans_.push_back(spec_from_json(j));
        } catch (const std::exception& e) {
            throw std::runtime_error(
                loaded_path() + " 读不懂。它记着哪些账户可能还有持仓，先人工检查：" + e.what());
        }
    }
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
        write_atomically(loaded_path(), list.dump(2) + "\n");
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
    std::erase_if(rejected_, [&](const auto& r) {
        return !r.first.starts_with("account:") && std::ranges::find(names, r.first) == names.end();
    });
    for (auto& [id, s] : running_) {
        if (s.state == State::Retiring)
            continue;
        if (std::ranges::find(names, s.name) == names.end()) {
            retire(s, now, "目录没有了");
        } else if (s.expires_at_ns > 0 && now >= s.expires_at_ns) {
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
    for (const auto& name : names)
        consider(name, now);
    for (const auto& o : std::exchange(orphans_, {}))
        adopt_orphan(o, now);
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
        AccountSpec spec{.strategy_id = m.strategy_id,
                         .account_id = m.account_id,
                         .capital = m.capital,
                         .leverage_bp = m.leverage_bp,
                         .bar_minutes = 0,
                         .instruments = m.instruments};
        const approval::Mode mode = policy_.accounts.at(m.account_id);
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
            if (spec == now_running && mode == s.mode && m.sha256 == s.sha256)
                s.expires_at_ns = m.expires_at_ns; // 只是续签
            else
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

        Instance s;
        s.spec = std::move(spec);
        s.name = name;
        s.sha256 = m.sha256;
        s.wasm = std::move(m.wasm);
        s.expires_at_ns = m.expires_at_ns;
        s.mode = mode;
        open_module(s, now);
        auto listed = s.spec.instruments, declared = s.host->spec().instruments;
        std::ranges::sort(listed);
        std::ranges::sort(declared);
        if (listed != declared)
            throw std::invalid_argument("清单里的品种和模块自己声明的不一致");
        s.spec.bar_minutes = s.host->spec().bar_minutes;
        s.spec.instruments = s.host->spec().instruments;
        // 在这里先配一遍：配不出来的，不能等到核心线程上才发现
        oms::Desk({make_account(config_, s.spec)});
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
                                         {"mode", mode == approval::Mode::Live ? "live" : "paper"},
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

void Strategies::open_module(Instance& s, std::int64_t now) {
    s.host = std::make_unique<backtest::StrategyHost>(s.wasm, config_.refdata);
    // 同一个策略、同一个 .wasm 接着写一个文件，每次打开自动写一条重启标记
    s.log = std::make_unique<wasm::InputLogWriter>(config_.state_dir + "/inputs/" + s.name + "-" +
                                                       s.sha256.substr(0, 12) + ".log",
                                                   s.spec.strategy_id, s.wasm);
    s.host->set_input_log(s.log.get());
    s.created_ns = now;
    s.cursor_ns = s.warm_until_ns = 0;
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
        s.bars.push_back({*k, now, m.mono_ns});
        while (s.bars.front().k.open_time_ns <
               s.bars.back().k.open_time_ns - config_.history_minutes * kMinuteNs)
            s.bars.pop_front();
    } else if (auto* f = std::get_if<Funding>(&m.msg); f && f->settled) {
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
    if (now >= next_scan_ns_) {
        next_scan_ns_ = now + kMinuteNs;
        scan(now);
        worked = true;
    }
    // 没有新的线时也要看一眼：在等的那根可能等够时间了
    for (auto& [id, s] : running_)
        if (s.state == State::Running)
            while (s.state == State::Running && pump(s, now))
                worked = true;
    return worked;
}

// 找下一分钟，够齐了就调用。返回有没有调用。约定和 apps/backtest/engine.cpp 一样：
//   某个品种这一分钟没有线，就不放进去，别的照常；全都没有的分钟跳过。
// 不同的是回测知道「没有」，这里只能等：一根线到了以后，再等 bar_wait 别的品种还没来，就当它没有。
bool Strategies::pump(Instance& s, std::int64_t now) {
    const auto& instruments = s.host->instruments();
    if (s.warm_until_ns == 0) {
        // 刚启动，网关还在补历史线。补到最近一两分钟才算补完
        const bool caught_up = std::ranges::all_of(instruments, [&](const Instrument& i) {
            const auto& bars = series_[i.id].bars;
            return !bars.empty() &&
                   bars.back().k.open_time_ns >= now - now % kMinuteNs - 2 * kMinuteNs;
        });
        if (!caught_up && now - s.created_ns < kHistoryWaitNs)
            return false;
        s.warm_until_ns = now - now % kMinuteNs;
    }
    std::int64_t open_time = INT64_MAX, first_arrival = INT64_MAX;
    bool complete = true;
    for (const auto& i : instruments) {
        const auto& bars = series_[i.id].bars;
        auto it = std::ranges::lower_bound(bars, s.cursor_ns, {},
                                           [](const Bar& b) { return b.k.open_time_ns; });
        if (it == bars.end())
            complete = false;
        else
            open_time = std::min(open_time, it->k.open_time_ns);
    }
    if (open_time == INT64_MAX)
        return false;
    if (!complete) {
        for (const auto& i : instruments) {
            const auto& bars = series_[i.id].bars;
            auto it = std::ranges::lower_bound(bars, open_time, {},
                                               [](const Bar& b) { return b.k.open_time_ns; });
            if (it != bars.end() && it->k.open_time_ns == open_time)
                first_arrival = std::min(first_arrival, it->arrived_ns);
        }
        if (now < first_arrival + config_.bar_wait_ns)
            return false;
    }
    run(s, open_time, now);
    return true;
}

void Strategies::run(Instance& s, std::int64_t open_time, std::int64_t now) {
    const std::int64_t close = open_time + kMinuteNs;
    s.cursor_ns = close;
    // 断线很久才补回来的线，核心线程反正不收它的目标（晚于一根 K 线的周期），也按预热算
    const bool warmup = close <= s.warm_until_ns || now - close > s.spec.bar_minutes * kMinuteNs;
    if (close <= s.warm_until_ns)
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
            auto it = std::ranges::lower_bound(series.bars, open_time, {},
                                               [](const Bar& b) { return b.k.open_time_ns; });
            if (it == series.bars.end() || it->k.open_time_ns != open_time)
                continue;
            const Kline& b = it->k;
            mono = std::max(mono, it->mono_ns);
            // 收盘时刻（含）之前最近一次结算的费率
            auto next = std::ranges::upper_bound(series.rates, close, {},
                                                 [](const auto& r) { return r.first; });
            const std::int64_t rate = next == series.rates.begin() ? 0 : std::prev(next)->second;
            auto w = weights_.find({s.spec.strategy_id, id});
            s.host->add(k, {b.open, b.high, b.low, b.close,
                            to_double(b.volume, instruments[k].qty_exp), rate,
                            w == weights_.end() ? 0.0 : w->second});
        }
        // 实盘不知道哪个品种「刚收到的是下线前最后一根」，所以没有要去掉的目标
        auto targets = s.host->run(close, warmup, [](std::uint32_t) { return true; });
        alive_();
        if (warmup)
            return; // 预热是补状态，不是要按那时候的目标下单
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

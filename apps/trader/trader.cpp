#include "trader.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "paper_gateway.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/idle.hpp"

namespace quant::trader {

using namespace core;

namespace {
// 时钟往回跳了这么多就退出重来，见 run_core
constexpr std::int64_t kMaxClockBack = 5 * kSecondNs;
} // namespace

// 一个场所：网关，加上它发往三个线程的队列。同时是网关的 sink，跑在它的 io 线程上。
struct Trader::Venue final : venues::EventSink {
    core::Venue id{};
    int cpu = -1;
    Clock clock;
    std::unique_ptr<PaperGateway> gateway;
    Queue<Stamped, kMarketQueue> to_core{"io→core"};
    Inbox<Stamped> to_strategy;
    Queue<Msg, kMarketQueue> to_recorder{"io→recorder"};
    byte_ring raw{std::size_t{1} << 24};
    std::atomic<std::uint64_t> raw_dropped{0};
    Histogram frame_to_queue;

    void on_event(const Msg& msg) override {
        const std::int64_t mono = mono_now_ns(), utc = clock();
        const auto* bar = std::get_if<Kline>(&msg);
        const auto* funding = std::get_if<Funding>(&msg);
        // 启动时补的历史：线和已经结算过的费率。只给策略预热，不算延迟，也不能让核心线程再记一次账
        const bool past = (bar && bar->backfill) || (funding && funding->settled == 2);
        std::int64_t frame_mono = 0;
        bool market = false;
        std::visit(
            [&]<class M>(const M& m) {
                if constexpr (requires { m.recv_ts; })
                    if (!past)
                        frame_mono = mono - std::clamp<std::int64_t>(utc - m.recv_ts, 0, kMinuteNs);
                market = std::is_same_v<M, Bbo> || std::is_same_v<M, Kline> ||
                         std::is_same_v<M, Funding> || std::is_same_v<M, MdStatus>;
            },
            msg);
        const Stamped s{msg, frame_mono};
        if (bar || funding)
            to_strategy.push(s);
        if (!bar && !past)
            to_core.push(s);
        if (market)
            to_recorder.try_push(msg); // 满了就丢，计在 dropped 里
        if (frame_mono)
            frame_to_queue.record(mono_now_ns() - frame_mono);
    }
    void on_raw(std::int64_t ts, std::uint32_t conn, std::span<const char> frame) override {
        if (!raw.try_push(ts, conn, frame))
            raw_dropped.fetch_add(1, std::memory_order_relaxed);
    }
};

Trader::Trader(Config config, Clock clock, Factory factory)
    : config_(std::move(config)), clock_(clock ? std::move(clock) : Clock(utc_now_ns)),
      boot_ns_(clock_()), build_(build_hash()) {
    for (const auto& dir : {config_.state_dir, config_.record_dir, config_.results_dir})
        std::filesystem::create_directories(dir);
    // 两个进程用同一份存盘、同一批账户，会互相撤单、互相覆盖
    const std::string lock = config_.state_dir + "/lock";
    lock_fd_ = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd_ < 0 || ::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
        const std::string why = std::system_category().message(errno);
        if (lock_fd_ >= 0)
            ::close(lock_fd_);
        throw std::runtime_error(lock + " 锁不上，可能已经有一个交易进程在跑：" + why);
    }

    saved_ = load_state(config_.state_dir + "/state.json");
    // 订单号里有启动秒数。一秒内重启两次，或者时钟往回拨过，也不能重复
    last_start_sec_ =
        std::max(saved_.start_sec + 1, static_cast<std::uint32_t>(boot_ns_ / kSecondNs));
    saved_.start_sec = last_start_sec_;
    save_state(config_.state_dir + "/state.json", saved_);
    live_orders_.reserve(256);

    for (const auto& settings : config_.venues) {
        auto v = std::make_unique<Venue>();
        v->id = settings.venue;
        v->cpu = settings.cpu;
        v->clock = clock_;
        venues::MarketConfig market = config_.market_of(settings, boot_ns_);
        const std::vector<LiveAccount> live = live_accounts(config_, settings.venue);
        std::set<std::uint32_t> live_ids;
        for (const LiveAccount& a : live) {
            live_ids.insert(a.account_id);
            log("main", "账户 " + std::to_string(a.account_id) + " 是实盘，会真的下单");
        }
        std::map<std::uint32_t, std::uint32_t> paper; // 账户 → 最近在用它的策略
        for (const auto& [id, a] : config_.accounts)
            if (a.venue == settings.venue && a.mode == approval::Mode::Paper) {
                const auto last = saved_.accounts.find(id);
                paper[id] = last == saved_.accounts.end() ? 0 : last->second.strategy_id;
            }
        auto instruments = market.instruments;
        auto inner = factory(settings, std::move(market), live, clock_);
        // 不管有没有模拟账户都包一层：没有实盘账户时，命令没有路能走到真网关
        v->gateway =
            std::make_unique<PaperGateway>(std::move(inner), std::move(instruments), paper,
                                           std::move(live_ids), config_.state_dir, clock_, events_);
        venues_.push_back(std::move(v));
    }

    engine_ = std::make_unique<CoreEngine>(config_, saved_, boot_ns_);
    core_log_ = std::make_unique<CoreLog>(config_.state_dir, boot_ns_, build_, config_, saved_);
    recorder_ =
        std::make_unique<Recorder>(config_.record_dir, build_, config_.min_free_bytes, events_);
    strategies_ = std::make_unique<Strategies>(
        config_, boot_ns_, events_, saved_.disabled,
        [this](const FromStrategy& m) {
            // 断线很久以后补跑，策略一口气能给出几万个目标
            if (!strategy_to_core_.push_waiting(m, stop_core_))
                delete m.spec;
        },
        [this] { strategy_beat_.mono = mono_now_ns(); });
    admin_ = std::make_unique<Admin>(
        config_, boot_ns_, build_, saved_, events_,
        Admin::Hooks{.next = [this](CoreOut& m) { return core_to_admin_.try_pop(m); },
                     .command =
                         [this](const AdminCmd& c) {
                             admin_to_core_.push(c);
                             admin_to_strategy_.push(c);
                         },
                     .metrics = [this](std::string& out) { write_metrics(out); },
                     .healthy = [this] { return healthy(); },
                     .clock = clock_});
}

Trader::~Trader() {
    stop();
    FromStrategy left;
    while (strategy_to_core_.try_pop(left))
        delete left.spec;
    if (lock_fd_ >= 0)
        ::close(lock_fd_);
}

template <class F> void Trader::spawn(const char* name, int cpu, std::thread& t, F body) {
    t = std::thread([name, cpu, body] {
        if (cpu >= 0 && !pin_this_thread(cpu))
            log(name, "绑核没成功");
        try {
            body();
        } catch (const std::exception& e) {
            // 这些线程里漏出来的异常都是「日志写不进去」或者程序自己的错，接着跑没有依据
            fatal(name, e.what());
        }
    });
}

void Trader::start() {
    started_ = true;
    events_.add("main",
                {.ts = boot_ns_, .kind = "restart", .scope = "all", .detail = {{"build", build_}}});
    const std::int64_t mono = mono_now_ns();
    for (Heartbeat* b : {&core_beat_, &strategy_beat_, &recorder_beat_})
        b->mono = mono;
    // 先起消费的，再起生产的
    spawn("recorder", config_.cpu_recorder, recorder_thread_, [this] { run_recorder(); });
    spawn("core", config_.cpu_core, core_, [this] { run_core(); });
    spawn("strategy", config_.cpu_strategy, strategy_, [this] { run_strategy(); });
    for (auto& v : venues_) {
        v->gateway->start(*v);
        if (v->cpu >= 0)
            v->gateway->post([cpu = v->cpu] {
                if (!pin_this_thread(cpu))
                    log("io", "绑核没成功");
            });
    }
    admin_->start();
    notify_systemd("READY=1");
    log("main", "已启动，运维接口在 127.0.0.1:" + std::to_string(admin_port()));
}

void Trader::stop() {
    if (!started_ || std::exchange(stopped_, true))
        return;
    notify_systemd("STOPPING=1");
    events_.add("main", {.ts = clock_(), .kind = "stop", .scope = "all"});
    // 核心线程最先停：它要趁网关还在的时候撤单、等回报
    stop_core_ = true;
    core_.join();
    stop_strategy_ = true;
    strategy_.join();
    for (auto& v : venues_)
        v->gateway->stop();
    stop_recorder_ = true;
    recorder_thread_.join();
    admin_->stop();
    log("main", "已退出");
}

// ---- 策略线程、录制线程 ----

void Trader::run_strategy() {
    Idle idle(config_.idle);
    std::vector<Stamped> batch;
    while (!stop_strategy_) {
        const std::int64_t now = clock_();
        bool worked = false;
        for (auto& v : venues_)
            if (v->to_strategy.take(batch)) {
                for (const Stamped& m : batch)
                    strategies_->on_market(m, now);
                worked = true;
            }
        for (Msg c; core_to_strategy_.try_pop(c); worked = true)
            strategies_->on_core(c);
        // 一轮只处理一条：启用一个策略要编译、加载一遍，最多两秒多，几条连着做，别的就全停了
        if (AdminCmd c; admin_to_strategy_.try_pop(c)) {
            strategies_->on_admin(c, now);
            worked = true;
        }
        worked |= strategies_->step(now);
        strategy_beat_.mono = mono_now_ns();
        if (worked) {
            idle.reset();
        } else {
            strategy_beat_.idle_at = now;
            idle.wait();
        }
    }
}

void Trader::run_recorder() {
    Idle idle(config_.idle);
    std::vector<char> frame;
    for (;;) {
        const bool stopping = stop_recorder_; // 先看标志再清空队列：最后一批不会漏
        bool worked = false;
        for (auto& v : venues_) {
            Msg m;
            for (int i = 0; i < 1024 && v->to_recorder.try_pop(m); ++i) {
                recorder_->market(v->id, m);
                worked = true;
            }
            std::int64_t ts = 0;
            std::uint32_t conn = 0;
            for (int i = 0; i < 1024 && v->raw.try_pop(ts, conn, frame); ++i) {
                recorder_->raw(v->id, ts, conn, frame);
                worked = true;
            }
        }
        const std::int64_t now = clock_();
        recorder_->step(now);
        recorder_beat_.mono = mono_now_ns();
        if (worked) {
            idle.reset();
        } else if (stopping) {
            break;
        } else {
            recorder_beat_.idle_at = now;
            idle.wait();
        }
    }
    recorder_->close();
}

// ---- 核心线程 ----

void Trader::run_core() {
    Idle idle(config_.idle);
    for (const auto& l : engine_->desk().circuits().levels())
        core_to_admin_.push(LevelView{l});
    while (!stop_core_) {
        const std::int64_t now = clock_();
        bool worked = false;
        if (now < last_tick_ - kMaxClockBack) {
            // 订单什么时候发的、行情什么时候到的，记的都是跳之前的时刻，和现在没法比了：超时、对账、
            // 行情陈旧全都不准。等时钟自己追上来，这段时间就没有人管；不如退出，重启后从头恢复。
            // 只跳几秒的不用管，相当于少了几个 Tick。
            core_log_->flush();
            fatal("core", "系统时钟往回跳了 " + std::to_string((last_tick_ - now) / kSecondNs) +
                              " 秒，退出重来");
        }
        if (now - last_tick_ >= config_.tick_ns) {
            last_tick_ = now;
            process({.msg = Tick{now}, .mono_ns = 0, .spec = nullptr});
            core_log_->flush(); // 忙的时候也至少每个 tick 写一次
            worked = true;
        }
        // 一轮里每条队列最多取这么多，行情再多也轮得到运维命令
        for (auto& v : venues_) {
            Stamped m;
            for (int i = 0; i < 256 && v->to_core.try_pop(m); ++i) {
                process({.msg = m.msg, .mono_ns = m.mono_ns, .spec = nullptr});
                worked = true;
            }
        }
        for (FromStrategy m; strategy_to_core_.try_pop(m); worked = true)
            process(m);
        for (AdminCmd c; admin_to_core_.try_pop(c); worked = true)
            process({.msg = c, .mono_ns = 0, .spec = nullptr});
        core_beat_.mono = mono_now_ns();
        if (worked) {
            idle.reset();
        } else {
            core_log_->flush(); // 没有新东西时什么都不做
            core_beat_.idle_at = now;
            idle.wait();
        }
    }
    shut_down_orders();
    core_log_->finish();
}

PaperGateway& Trader::gateway_of(std::uint32_t account) {
    const auto venue = config_.accounts.at(account).venue;
    return *(*std::ranges::find(venues_, venue, [](const auto& v) { return v->id; }))->gateway;
}

void Trader::process(const FromStrategy& in) {
    const std::int64_t started = mono_now_ns();
    // 先记再处理。这里只写进内存，手头的消息处理完、或者到了下一个 Tick 才写盘，
    // 所以被杀或断电会少最后这一小段。
    core_log_->input(in.msg);
    std::unique_ptr<const AccountSpec> given(in.spec);
    std::optional<AccountSpec> spec;
    if (given) {
        spec = *given;
        const std::int64_t ts = std::get<StrategyStatus>(in.msg).ts;
        spec->start_sec = last_start_sec_ =
            std::max(last_start_sec_ + 1, static_cast<std::uint32_t>(ts / kSecondNs));
        spec->disabled = saved_.disabled.contains(spec->strategy_id);
        // 参照点跟着「账户 + 策略」走：换了策略，不能拿上一个的峰值算它的回撤
        if (auto it = saved_.accounts.find(spec->account_id);
            it != saved_.accounts.end() && it->second.strategy_id == spec->strategy_id)
            spec->marks = it->second.marks;
        if (auto it = saved_.leftovers.find(spec->account_id); it != saved_.leftovers.end())
            spec->leftovers = it->second;
        strategy_of_[spec->account_id] = spec->strategy_id;
        core_log_->account(*spec);
        // 赶在 engine 发撤单、要快照之前。投递和命令走同一条路，先后不会乱
        if (config_.accounts.at(spec->account_id).mode == approval::Mode::Paper)
            gateway_of(spec->account_id).assign(spec->account_id, spec->strategy_id, spec->capital);
    }
    engine_->on(in.msg, spec ? &*spec : nullptr);
    for (const auto& c : engine_->commands()) {
        gateway_of(c.account_id).send(c);
        if (c.kind == GatewayCmd::Kind::New)
            live_orders_.push_back({c.order.cl_id, c.account_id});
    }
    if (!engine_->commands().empty()) {
        const std::int64_t sent = mono_now_ns();
        core_to_gateway_.record(sent - started);
        if (in.mono_ns && std::holds_alternative<Exec>(in.msg))
            exec_to_gateway_.record(sent - in.mono_ns);
        if (in.mono_ns && std::holds_alternative<TargetWeight>(in.msg))
            bar_to_gateway_.record(sent - in.mono_ns);
    }
    if (in.mono_ns && !std::holds_alternative<TargetWeight>(in.msg))
        frame_to_core_.record(mono_now_ns() - in.mono_ns);
    if (!engine_->commands().empty() || !engine_->events().empty())
        core_log_->output(*engine_);
    publish(in.msg);
}

void Trader::forget(std::uint64_t cl_id) {
    std::erase_if(live_orders_, [&](const auto& o) { return o.cl_id == cl_id; });
}

void Trader::publish_fill(const Exec& e) {
    const OrderStatus s = e.report.status;
    if ((s == OrderStatus::Filled || s == OrderStatus::Canceled || s == OrderStatus::Rejected) &&
        e.report.reason != RejectReason::UnknownOrder)
        forget(e.report.cl_id);
    if (e.report.fill_qty > 0 || e.report.fee != 0)
        core_to_admin_.push(FillView{strategy_of_[e.account_id], e});
}

void Trader::publish(const Msg& msg) {
    oms::Desk& desk = engine_->desk();
    if (!engine_->events().empty()) {
        for (const auto& e : engine_->events())
            core_to_admin_.push(e);
        for (const auto& l : desk.circuits().levels())
            core_to_admin_.push(LevelView{l});
    }
    if (auto* e = std::get_if<Exec>(&msg)) {
        publish_fill(*e);
    } else if (auto* n = std::get_if<NotFound>(&msg)) {
        forget(n->cl_id);
    } else if (auto* f = std::get_if<Funding>(&msg); f && f->settled) {
        const Instrument* i = config_.instrument(f->instrument_id);
        for (const auto& a : desk.accounts())
            if (std::int64_t held = a->oms().venue_position(f->instrument_id); i && held != 0)
                core_to_admin_.push(
                    FundingView{a->config().oms.account_id,
                                mul_div_round(notional(f->mark, i->price_exp, held, i->qty_exp),
                                              f->rate, kMoneyOne)});
    }

    std::int64_t now = last_tick_;
    if (std::holds_alternative<Tick>(msg)) {
        if (const std::int64_t minute = now / kMinuteNs; minute != last_minute_) {
            last_minute_ = minute;
            for (const auto& a : desk.accounts())
                if (a->phase() != oms::Phase::Reconciling)
                    core_to_admin_.push(EquityView{.ts = minute * kMinuteNs,
                                                   .account_id = a->config().oms.account_id,
                                                   .strategy_id = a->config().oms.strategy_id,
                                                   .equity = a->equity()});
        }
        if (now >= next_publish_) {
            next_publish_ = now + kSecondNs;
            publish_accounts(now, true);
        }
    } else if (std::holds_alternative<Exec>(msg) || std::holds_alternative<AdminCmd>(msg) ||
               std::holds_alternative<StrategyStatus>(msg) ||
               std::holds_alternative<AccountState>(msg) ||
               std::holds_alternative<PositionState>(msg)) {
        publish_accounts(now, false);
    }

    for (const oms::Unloaded& u : desk.take_unloaded()) {
        // 账户已经从 Desk 里去掉了，剩下的只有号
        AccountView gone{};
        gone.ts = now;
        gone.account_id = u.account_id;
        gone.strategy_id = u.strategy_id;
        gone.disabled = saved_.disabled.contains(u.strategy_id);
        gone.removed = true;
        gone.marks = saved_.accounts[u.account_id].marks;
        core_to_admin_.push(gone);
        saved_.leftovers[u.account_id] = u.leftovers;
        for (const auto& [id, position] : u.leftovers)
            core_to_admin_.push(LeftoverView{
                .ts = now, .account_id = u.account_id, .instrument_id = id, .position = position});
        std::erase_if(sent_weights_, [&](const auto& w) { return w.first.first == u.strategy_id; });
        core_to_strategy_.push(StrategyStatus{
            .ts = now, .strategy_id = u.strategy_id, .state = StrategyStatus::State::Unloaded});
    }
}

// all：每秒一次的整份。不是整份时，只发变了的持仓比例。
void Trader::publish_accounts(std::int64_t now, bool all) {
    core_to_admin_.push(CoreStats{engine_->desk().bad_admin_cmds()});
    for (const auto& a : engine_->desk().accounts()) {
        const oms::Config& c = a->config().oms;
        const oms::Counters& o = a->oms().counters();
        const oms::RuntimeCounters& r = a->counters();
        core_to_admin_.push(AccountView{.ts = now,
                                        .account_id = c.account_id,
                                        .strategy_id = c.strategy_id,
                                        .venue = c.venue,
                                        .phase = static_cast<std::uint8_t>(a->phase()),
                                        .state = a->oms().state(),
                                        .disabled = a->disabled(),
                                        .removed = false,
                                        .start_sec = c.start_sec,
                                        .equity = a->equity(),
                                        .marks = a->marks(),
                                        .orders = o.orders,
                                        .risk_rejects = o.risk_rejects,
                                        .venue_rejects = o.venue_rejects,
                                        .unexpected_reports = o.unexpected_reports,
                                        .timeouts = o.timeouts,
                                        .pauses = o.pauses,
                                        .recovery_retries = r.recovery_retries,
                                        .late_targets = r.late_targets,
                                        .bad_targets = r.bad_targets,
                                        .snapshot_timeouts = r.snapshot_timeouts,
                                        .bad_snapshots = r.bad_snapshots,
                                        .late_snapshots = r.late_snapshots,
                                        .reconcile_skipped = r.reconcile_skipped_in_a_row});
        // 以后同一个策略在这个进程里重新加载，从这里接着
        saved_.accounts[c.account_id].strategy_id = c.strategy_id;
        saved_.accounts[c.account_id].marks = a->marks();
        if (a->disabled())
            saved_.disabled.insert(c.strategy_id);
        else
            saved_.disabled.erase(c.strategy_id);
        for (const auto& i : a->config().instruments) {
            const double weight = a->oms().position_weight(i.id);
            auto [last, first] = sent_weights_.try_emplace({c.strategy_id, i.id}, weight);
            if (!all && !first && last->second == weight)
                continue;
            last->second = weight;
            core_to_admin_.push(PositionView{.ts = now,
                                             .account_id = c.account_id,
                                             .instrument_id = i.id,
                                             .position = a->oms().position(i.id),
                                             .venue_diff = a->oms().venue_diff(i.id),
                                             .weight = weight});
            core_to_strategy_.push(StrategyView{.ts = now,
                                                .strategy_id = c.strategy_id,
                                                .instrument_id = i.id,
                                                .position_weight = weight});
        }
    }
}

// 退出前撤掉全部挂单，不平仓：重启一次就平一次仓，手续费和滑点都是白花的。
// 从这里起不再把消息交给 Desk，否则撤单的回报一到，它会马上又挂一张新的。
// 这一段也不写进输入日志，所以重放到这里为止，和当时的输出还是逐条一致。
void Trader::shut_down_orders() {
    for (const auto& a : engine_->desk().accounts()) {
        const oms::Config& c = a->config().oms;
        const auto venue = engine_->desk().circuits().level(risk::Scope::Venue,
                                                            static_cast<std::uint32_t>(c.venue));
        if (venue == risk::CircuitState::Unavailable) {
            log("core", "场所断着，账户 " + std::to_string(c.account_id) +
                            " 的挂单撤不了，靠交易所的超时撤单和下次启动");
            std::erase_if(live_orders_,
                          [&](const auto& o) { return o.account_id == c.account_id; });
            continue;
        }
        gateway_of(c.account_id)
            .send({.sent_ns = clock_(),
                   .kind = GatewayCmd::Kind::CancelAll,
                   .account_id = c.account_id,
                   .order = {}});
    }
    const std::int64_t deadline = mono_now_ns() + 5 * kSecondNs;
    while (!live_orders_.empty() && mono_now_ns() < deadline) {
        Stamped m;
        for (auto& v : venues_)
            while (v->to_core.try_pop(m))
                if (auto* e = std::get_if<Exec>(&m.msg))
                    publish_fill(*e); // 撤单途中成交的也要记进结果
        core_beat_.mono = mono_now_ns();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!live_orders_.empty())
        log("core", "有 " + std::to_string(live_orders_.size()) +
                        " 张单 5 秒内没有等到撤单的回报，下次启动会先撤单再对账");
}

// ---- 指标 ----

bool Trader::healthy() const {
    const std::int64_t oldest = mono_now_ns() - 5 * kSecondNs;
    return core_beat_.mono > oldest && strategy_beat_.mono > oldest &&
           recorder_beat_.mono > oldest && std::ranges::all_of(venues_, [&](const auto& v) {
               return v->gateway->heartbeat_ns() > oldest;
           });
}

bool Trader::settled(std::int64_t now) const {
    return core_beat_.idle_at >= now && strategy_beat_.idle_at >= now &&
           strategy_to_core_.depth() == 0 && core_to_strategy_.depth() == 0 &&
           std::ranges::all_of(venues_, [](const auto& v) {
               return v->to_core.depth() == 0 && v->to_strategy.depth() == 0 &&
                      v->to_recorder.depth() == 0;
           });
}

void Trader::write_metrics(std::string& out) const {
    const std::int64_t mono = mono_now_ns();
    auto age = [&](const std::string& thread, std::int64_t beat) {
        const std::int64_t ms = std::max<std::int64_t>(mono - beat, 0) / 1'000'000;
        out += "quant_trader_heartbeat_age_seconds{thread=\"" + thread + "\"} " +
               format_fixed(ms, 3) + "\n";
    };
    out += "# TYPE quant_trader_heartbeat_age_seconds gauge\n";
    age("core", core_beat_.mono);
    age("strategy", strategy_beat_.mono);
    age("recorder", recorder_beat_.mono);
    age("admin", admin_->heartbeat().mono);
    for (const auto& v : venues_)
        age("io-" + std::string(to_string(v->id)), v->gateway->heartbeat_ns());

    auto queues = [&](auto line) {
        for (const auto& v : venues_) {
            const std::string venue(to_string(v->id));
            line("io-" + venue, "core", v->to_core.depth(), v->to_core.dropped());
            line("io-" + venue, "strategy", v->to_strategy.depth(), std::uint64_t{0}); // 不限长
            line("io-" + venue, "recorder", v->to_recorder.depth(), v->to_recorder.dropped());
            line("io-" + venue, "recorder_raw", std::uint64_t{0}, v->raw_dropped.load());
        }
        line("strategy", "core", strategy_to_core_.depth(), strategy_to_core_.dropped());
        line("core", "strategy", core_to_strategy_.depth(), core_to_strategy_.dropped());
        line("core", "admin", core_to_admin_.depth(), core_to_admin_.dropped());
        line("admin", "core", admin_to_core_.depth(), admin_to_core_.dropped());
        line("admin", "strategy", admin_to_strategy_.depth(), admin_to_strategy_.dropped());
    };
    auto label = [](const std::string& from, const std::string& to) {
        return "{from=\"" + from + "\",to=\"" + to + "\"} ";
    };
    out += "# TYPE quant_trader_queue_depth gauge\n";
    queues([&](const std::string& from, const std::string& to, std::uint64_t depth, std::uint64_t) {
        if (to != "recorder_raw") // 字节环没有条数
            out += "quant_trader_queue_depth" + label(from, to) + std::to_string(depth) + "\n";
    });
    out += "# TYPE quant_trader_queue_dropped_total counter\n";
    queues([&](const std::string& from, const std::string& to, std::uint64_t,
               std::uint64_t dropped) {
        out +=
            "quant_trader_queue_dropped_total" + label(from, to) + std::to_string(dropped) + "\n";
    });

    out += "# TYPE quant_trader_recorder_stopped gauge\nquant_trader_recorder_stopped " +
           std::to_string(recorder_->stopped()) +
           "\n# TYPE quant_trader_recorder_skipped_total counter\n"
           "quant_trader_recorder_skipped_total " +
           std::to_string(recorder_->skipped()) + "\n";

    out += "# TYPE quant_trader_latency_seconds histogram\n";
    constexpr std::string_view kName = "quant_trader_latency_seconds";
    for (const auto& v : venues_)
        v->frame_to_queue.write_prometheus(
            out, kName, "stage=\"frame_to_queue\",venue=\"" + std::string(to_string(v->id)) + "\"");
    frame_to_core_.write_prometheus(out, kName, "stage=\"frame_to_core_done\"");
    core_to_gateway_.write_prometheus(out, kName, "stage=\"core_to_gateway\"");
    exec_to_gateway_.write_prometheus(out, kName, "stage=\"exec_frame_to_gateway\"");
    bar_to_gateway_.write_prometheus(out, kName, "stage=\"bar_frame_to_gateway\"");
    // 各家网关各写各的一页，里面有同名的指标。Prometheus 规定一个指标的 TYPE 只能写一次、
    // 它的各行要连在一起，否则整页都不收。所以按指标重新归拢。
    std::map<std::string, std::string> families; // TYPE 那一行 → 后面的各行
    for (const auto& v : venues_) {
        std::string page;
        v->gateway->write_metrics(page);
        std::string* family = &families[""];
        std::istringstream lines(page);
        for (std::string line; std::getline(lines, line);)
            if (line.starts_with("# TYPE "))
                family = &families[line];
            else
                *family += line + "\n";
    }
    for (const auto& [type, lines] : families)
        out += (type.empty() ? "" : type + "\n") + lines;
}

} // namespace quant::trader

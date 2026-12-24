#include "admin.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <system_error>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>

#include "local_http.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/idle.hpp"

namespace quant::trader {

using namespace core;
using nlohmann::json;
namespace asio = boost::asio;

namespace {

constexpr const char* kThread = "admin";

const char* phase_name(std::uint8_t p) {
    switch (static_cast<oms::Phase>(p)) {
    case oms::Phase::Reconciling:
        return "reconciling";
    case oms::Phase::WaitingTarget:
        return "waiting_target";
    case oms::Phase::Active:
        return "active";
    }
    return "?";
}

std::optional<std::uint32_t> number(std::string_view text) {
    std::uint32_t v = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || end != text.data() + text.size() || v == 0)
        return std::nullopt;
    return v;
}

std::optional<std::pair<AdminCmd::Scope, std::uint32_t>> parse_scope(std::string_view text) {
    using Scope = AdminCmd::Scope;
    if (text == "all")
        return std::pair{Scope::All, 0u};
    const auto colon = text.find(':');
    if (colon == std::string_view::npos)
        return std::nullopt;
    const auto kind = text.substr(0, colon), rest = text.substr(colon + 1);
    if (kind == "venue") {
        const Venue v = venue_from(rest);
        if (v == Venue::None)
            return std::nullopt;
        return std::pair{Scope::Venue, static_cast<std::uint32_t>(v)};
    }
    const auto id = number(rest);
    if (!id || (kind != "account" && kind != "strategy"))
        return std::nullopt;
    return std::pair{kind == "account" ? Scope::Account : Scope::Strategy, *id};
}

std::optional<AdminCmd::Kind> parse_kind(std::string_view text) {
    using enum AdminCmd::Kind;
    constexpr std::pair<std::string_view, AdminCmd::Kind> kAll[] = {
        {"halt", Halt},     {"reduce-only", ReduceOnly}, {"flatten", Flatten},
        {"resume", Resume}, {"enable", EnableStrategy},  {"disable", DisableStrategy}};
    for (const auto& [name, kind] : kAll)
        if (name == text)
            return kind;
    return std::nullopt;
}

// 池子收走的手续费，倒推出来的：回报里的 fee 是它加上 gas。成交均价不含手续费，买入时多付的部分
// 按付出去的总数收，所以要除以 (1 − 费率)，和 libs/venues/uniswap_v3 的 settle 是同一个口径。
// 没成交（只花了 gas）时数量是 0，算出来也是 0。
Money pool_fee(const Instrument& i, const ExecReport& r) {
    return mul_div_round(notional(r.fill_price, i.price_exp, r.fill_qty, i.qty_exp), i.taker_fee,
                         r.side == Side::Buy ? kMoneyOne - i.taker_fee : kMoneyOne);
}

} // namespace

struct Admin::Server {
    Admin& admin;
    asio::io_context io{1};
    app::LocalHttp http;
    asio::steady_timer timer{io};

    // 回答的是此刻的，不是上一个 10 毫秒的，所以先收一遍
    Server(Admin& a, std::uint16_t port)
        : admin(a), http(io, port,
                         {.metrics =
                              [&a] {
                                  a.drain();
                                  return a.metrics_text();
                              },
                          .state =
                              [&a] {
                                  a.drain();
                                  return a.state_text();
                              },
                          .command = [&a](const std::string& body) { return a.command(body); }}) {}

    void every_10ms() {
        admin.tick();
        timer.expires_after(std::chrono::milliseconds(10));
        timer.async_wait([this](boost::system::error_code ec) {
            if (!ec)
                every_10ms();
        });
    }
};

// ---- 线程 ----

Admin::Admin(const Config& config, std::int64_t boot_ns, std::string build, SavedState saved,
             Events& events, Hooks hooks)
    : config_(config), boot_ns_(boot_ns), build_(std::move(build)), saved_(std::move(saved)),
      on_disk_(saved_), events_(events), hooks_(std::move(hooks)),
      results_(config.results_dir, boot_ns,
               [&] {
                   std::map<std::uint32_t, approval::Mode> modes;
                   for (const auto& [id, a] : config.accounts)
                       modes[id] = a.mode;
                   return modes;
               }()),
      server_(std::make_unique<Server>(*this, config.admin_port)) {}

Admin::~Admin() {
    stop();
}

std::uint16_t Admin::port() const {
    return server_->http.port();
}

void Admin::start() {
    beat_.mono = mono_now_ns();
    thread_ = std::thread([this] {
        if (config_.cpu_admin >= 0 && !pin_this_thread(config_.cpu_admin))
            log(kThread, "绑核没成功");
        server_->http.start();
        server_->every_10ms();
        server_->io.run();
    });
}

void Admin::stop() {
    if (!thread_.joinable())
        return;
    server_->io.stop();
    thread_.join();
    drain();
    save(true);
    results_.flush();
}

void Admin::tick() {
    const std::int64_t mono = mono_now_ns();
    beat_.mono = mono;
    drain();
    save(false);
    if (mono >= next_watchdog_mono_) {
        next_watchdog_mono_ = mono + kSecondNs;
        if (hooks_.healthy())
            notify_systemd("WATCHDOG=1");
    }
    beat_.idle_at = hooks_.clock();
}

void Admin::drain() {
    CoreOut m;
    while (hooks_.next(m))
        take(m);
    for (const auto& e : events_.take())
        results_.event(e);
    results_.flush();
}

void Admin::take(const CoreOut& m) {
    if (auto* a = std::get_if<AccountView>(&m)) {
        auto& saved = saved_.accounts[a->account_id];
        if (saved.strategy_id != a->strategy_id)
            saved = {.strategy_id = a->strategy_id, .marks = {}, .fees = 0, .funding = 0, .gas = 0};
        saved.marks = a->marks;
        if (a->start_sec > saved_.start_sec) {
            saved_.start_sec = a->start_sec;
            urgent_ = true;
        }
        if (a->disabled ? saved_.disabled.insert(a->strategy_id).second
                        : saved_.disabled.erase(a->strategy_id) > 0)
            urgent_ = true;
        if (a->removed) {
            accounts_.erase(a->account_id);
            std::erase_if(positions_,
                          [&](const auto& p) { return p.first.first == a->account_id; });
            urgent_ |= saved_.leftovers.erase(a->account_id) > 0; // 还有的话，紧接着就来
        } else {
            accounts_[a->account_id] = *a;
        }
    } else if (auto* p = std::get_if<PositionView>(&m)) {
        positions_[{p->account_id, p->instrument_id}] = *p;
    } else if (auto* f = std::get_if<FillView>(&m)) {
        const std::uint32_t account = f->exec.account_id;
        const ExecReport& r = f->exec.report;
        const Instrument* i = config_.instrument(r.instrument_id);
        if (r.fill_qty > 0 && i) {
            results_.fill(*f);
            ++fills_;
        } else if (r.fill_qty > 0) {
            // 有人在这个账户上手工买卖了配置之外的币。编号是网关临时编的，最高位是 1，数据库的列
            // 放不下，灌库会永远停在这一行；和行情、回测也对不上。所以只记成事件，不写成交行
            events_.add(kThread, {.ts = r.ts_ns,
                                  .kind = "foreign_fill",
                                  .scope = scope_name(AdminCmd::Scope::Account, account),
                                  .detail = {{"instrument_id", r.instrument_id},
                                             {"side", r.side == Side::Buy ? 1 : -1},
                                             {"price", r.fill_price},
                                             {"qty", r.fill_qty},
                                             {"fee", r.fee},
                                             {"why", "配置之外的品种，多半是有人手工下的单"}}});
        }
        auto& saved = saved_.accounts[account];
        saved.fees += r.fee;
        if (i && i->kind == Kind::Spot && config_.accounts.at(account).mode == approval::Mode::Live)
            saved.gas += r.fee - pool_fee(*i, r);
        urgent_ = true;
    } else if (auto* paid = std::get_if<FundingView>(&m)) {
        saved_.accounts[paid->account_id].funding += paid->paid;
    } else if (auto* l = std::get_if<LeftoverView>(&m)) {
        saved_.leftovers[l->account_id][l->instrument_id] = l->position;
        urgent_ = true;
        const Instrument* i = config_.instrument(l->instrument_id);
        events_.add(kThread,
                    {.ts = l->ts,
                     .kind = "leftover_position",
                     .scope = scope_name(AdminCmd::Scope::Account, l->account_id),
                     .detail = {{"instrument_id", l->instrument_id},
                                {"position", format_fixed(l->position, i ? i->qty_exp : 0)},
                                {"why", "小于最小名义价值，交易所不收，留在账户里了"}}});
    } else if (auto* e = std::get_if<EquityView>(&m)) {
        // 链上实盘的权益是「现金加持仓市值」，gas 另用 ETH 付，不在里面；
        // 回测和模拟盘是从现金里扣掉的。衰减监控拿两边的日收益比，所以写结果时补扣。
        // 下单和风控用的权益不动
        const auto& saved = saved_.accounts[e->account_id];
        EquityView row = *e;
        row.equity -= saved.gas;
        results_.equity(row, saved.fees, saved.funding);
    } else if (auto* l = std::get_if<LevelView>(&m)) {
        const SavedState::LevelKey key{l->level.scope, l->level.id};
        levels_[key] = l->level;
        if (l->level.latched == risk::CircuitState::Active) {
            saved_.circuits.erase(key);
        } else {
            // 原因里写的是「最近一条规则要求的状态」，锁住的可能更严。存更严的那个
            risk::Trigger t = l->level.cause;
            t.state = l->level.latched;
            saved_.circuits[key] = t;
        }
        urgent_ = true;
    } else if (auto* c = std::get_if<risk::CircuitEvent>(&m)) {
        Event e{.ts = c->ts_ns,
                .kind = "circuit",
                .scope = scope_name(c->cause.scope, c->scope_id),
                .detail = {{"from", risk::to_string(c->from)},
                           {"to", risk::to_string(c->to)},
                           {"reason", risk::to_string(c->cause.reason)},
                           {"value", c->cause.value},
                           {"limit", c->cause.limit},
                           {"instrument_id", c->cause.instrument_id},
                           {"text", risk::describe(*c)}}};
        log(kThread, "熔断 " + e.scope + " " + e.detail.dump());
        results_.event(e);
    } else if (auto* s = std::get_if<CoreStats>(&m)) {
        stats_ = *s;
    }
}

void Admin::save(bool force) {
    const std::int64_t mono = mono_now_ns();
    if (!force && !urgent_ && mono < next_save_mono_)
        return;
    urgent_ = false;
    next_save_mono_ = mono + 10 * kSecondNs;
    auto text = [](const SavedState& s) { return to_json(s).dump(); };
    if (text(saved_) == text(on_disk_))
        return;
    try {
        save_state(config_.state_dir + "/state.json", saved_);
        on_disk_ = saved_;
        save_failing_ = false;
    } catch (const std::exception& e) {
        // 不退出：交易还在正常跑，退出反而立刻丢掉这些状态。一秒后再试，指标里能看到
        if (!std::exchange(save_failing_, true))
            log(kThread, e.what());
        next_save_mono_ = mono + kSecondNs;
    }
}

// ---- 命令 ----

std::pair<unsigned, std::string> Admin::command(const std::string& body) {
    auto refuse = [](const std::string& why) {
        return std::pair{400u, json{{"error", why}}.dump() + "\n"};
    };
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object() || j.size() != 2 || !j.contains("cmd") || !j.contains("scope") ||
        !j["cmd"].is_string() || !j["scope"].is_string())
        return refuse("正文要写成 {\"cmd\":\"halt\",\"scope\":\"strategy:3\"}");
    const auto kind = parse_kind(j["cmd"].get_ref<const std::string&>());
    if (!kind)
        return refuse("cmd 只能是 halt、reduce-only、flatten、resume、enable、disable");
    const auto scope = parse_scope(j["scope"].get_ref<const std::string&>());
    if (!scope)
        return refuse("scope 要写成 all、venue:<场所>、account:<号> 或 strategy:<号>");
    using Scope = AdminCmd::Scope;
    if ((*kind == AdminCmd::Kind::EnableStrategy || *kind == AdminCmd::Kind::DisableStrategy) &&
        scope->first != Scope::Strategy)
        return refuse("enable 和 disable 的范围只能是一个策略");
    // 号写错了要当场告诉人，不能让他以为已经停了
    const bool known =
        scope->first == Scope::All || std::ranges::any_of(accounts_, [&](const auto& item) {
            const AccountView& a = item.second;
            return scope->second == (scope->first == Scope::Account ? a.account_id
                                     : scope->first == Scope::Strategy
                                         ? a.strategy_id
                                         : static_cast<std::uint32_t>(a.venue));
        });
    if (!known)
        return refuse("现在没有 " + scope_name(scope->first, scope->second) + "，什么都没做");
    const AdminCmd cmd{
        .ts = hooks_.clock(), .kind = *kind, .scope = scope->first, .scope_id = scope->second};
    hooks_.command(cmd);
    events_.add(kThread, {.ts = cmd.ts,
                          .kind = "admin_cmd",
                          .scope = scope_name(cmd.scope, cmd.scope_id),
                          .detail = {{"cmd", j["cmd"]}}});
    return {200, json{{"ok", true}}.dump() + "\n"};
}

// ---- 展示 ----

std::string Admin::state_text() const {
    json accounts = json::array(), positions = json::array(), circuits = json::array();
    for (const auto& [id, a] : accounts_)
        accounts.push_back(
            {{"account_id", id},
             {"strategy_id", a.strategy_id},
             {"venue", to_string(a.venue)},
             {"mode", config_.accounts.at(id).mode == approval::Mode::Live ? "live" : "paper"},
             {"phase", phase_name(a.phase)},
             {"state", risk::to_string(a.state)},
             {"disabled", a.disabled},
             {"equity", format_fixed(a.equity, kMoneyExp)},
             {"day_start", format_fixed(a.marks.day_start, kMoneyExp)},
             {"peak", format_fixed(a.marks.peak, kMoneyExp)},
             {"fees", format_fixed(saved_.accounts.at(id).fees, kMoneyExp)},
             {"funding", format_fixed(saved_.accounts.at(id).funding, kMoneyExp)}});
    for (const auto& [key, p] : positions_) {
        const Instrument* i = config_.instrument(p.instrument_id);
        positions.push_back({{"account_id", p.account_id},
                             {"instrument_id", p.instrument_id},
                             {"symbol", i->symbol},
                             {"position", format_fixed(p.position, i->qty_exp)},
                             {"venue_diff", format_fixed(p.venue_diff, i->qty_exp)},
                             {"weight", p.weight}});
    }
    for (const auto& [key, l] : levels_)
        if (l.state() != risk::CircuitState::Active)
            circuits.push_back({{"scope", scope_name(l.scope, l.id)},
                                {"latched", risk::to_string(l.latched)},
                                {"automatic", risk::to_string(l.automatic)},
                                {"reason", risk::to_string(l.cause.reason)}});
    return json{{"boot_ns", boot_ns_},        {"build", build_},        {"now_ns", hooks_.clock()},
                {"accounts", accounts},       {"positions", positions}, {"circuits", circuits},
                {"disabled", saved_.disabled}}
               .dump(2) +
           "\n";
}

std::string Admin::metrics_text() const {
    std::string out = "# TYPE quant_trader_info gauge\nquant_trader_info{build=\"" + build_ +
                      "\"} 1\n# TYPE quant_trader_boot_seconds gauge\nquant_trader_boot_seconds " +
                      std::to_string(boot_ns_ / kSecondNs) + "\n";
    auto one = [&](const char* name, const char* type, std::uint64_t v) {
        out += std::string("# TYPE ") + name + " " + type + "\n" + name + " " + std::to_string(v) +
               "\n";
    };
    one("quant_trader_fills_total", "counter", fills_);
    one("quant_trader_bad_admin_cmds_total", "counter", stats_.bad_admin_cmds);
    one("quant_trader_results_pending", "gauge", results_.pending());
    one("quant_trader_state_save_failing", "gauge", save_failing_);

    auto per_account = [&](const std::string& name, const char* type, auto value) {
        out += "# TYPE quant_trader_" + name + " " + type + "\n";
        for (const auto& [id, a] : accounts_)
            out += "quant_trader_" + name + "{account=\"" + std::to_string(id) + "\",strategy=\"" +
                   std::to_string(a.strategy_id) + "\"} " + value(a) + "\n";
    };
    per_account("equity", "gauge",
                [](const AccountView& a) { return format_fixed(a.equity, kMoneyExp); });
    per_account("day_start", "gauge",
                [](const AccountView& a) { return format_fixed(a.marks.day_start, kMoneyExp); });
    per_account("peak", "gauge",
                [](const AccountView& a) { return format_fixed(a.marks.peak, kMoneyExp); });
    // 0 正常，1 只许减仓，2 停机，3 平仓，4 场所不可用
    per_account("circuit", "gauge", [](const AccountView& a) {
        return std::to_string(static_cast<unsigned>(a.state));
    });
    // 0 恢复中，1 等第一个目标，2 正常
    per_account("phase", "gauge",
                [](const AccountView& a) { return std::to_string(unsigned{a.phase}); });
    constexpr std::pair<const char*, std::uint64_t AccountView::*> kCounters[] = {
        {"orders_total", &AccountView::orders},
        {"risk_rejects_total", &AccountView::risk_rejects},
        {"venue_rejects_total", &AccountView::venue_rejects},
        {"unexpected_reports_total", &AccountView::unexpected_reports},
        {"order_timeouts_total", &AccountView::timeouts},
        {"instrument_pauses_total", &AccountView::pauses},
        {"recovery_retries_total", &AccountView::recovery_retries},
        {"late_targets_total", &AccountView::late_targets},
        {"bad_targets_total", &AccountView::bad_targets},
        {"snapshot_timeouts_total", &AccountView::snapshot_timeouts},
        {"bad_snapshots_total", &AccountView::bad_snapshots},
        {"late_snapshots_total", &AccountView::late_snapshots}};
    for (const auto& [name, field] : kCounters)
        per_account(name, "counter",
                    [field](const AccountView& a) { return std::to_string(a.*field); });
    per_account("reconcile_skipped_in_a_row", "gauge",
                [](const AccountView& a) { return std::to_string(a.reconcile_skipped); });

    out += "# TYPE quant_trader_position_weight gauge\n";
    for (const auto& [key, p] : positions_)
        out += "quant_trader_position_weight{account=\"" + std::to_string(p.account_id) +
               "\",instrument=\"" + std::to_string(p.instrument_id) + "\"} " +
               std::to_string(p.weight) + "\n";
    out += "# TYPE quant_trader_position_diff gauge\n"; // 和交易所对不上的数量，raw
    for (const auto& [key, p] : positions_)
        out += "quant_trader_position_diff{account=\"" + std::to_string(p.account_id) +
               "\",instrument=\"" + std::to_string(p.instrument_id) + "\"} " +
               std::to_string(p.venue_diff) + "\n";
    hooks_.metrics(out);
    return out;
}

} // namespace quant::trader

#include "paper_gateway.hpp"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace quant::trader {

using namespace core;
using nlohmann::json;

namespace {
constexpr std::int64_t kFundingGiveUpNs = 10 * kMinuteNs; // 到点之后这么久没有结算消息，就当漏了

bool finished(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::Canceled || s == OrderStatus::Rejected;
}
} // namespace

PaperGateway::PaperGateway(std::unique_ptr<venues::Gateway> inner,
                           std::vector<Instrument> instruments,
                           const std::map<std::uint32_t, std::uint32_t>& paper,
                           std::set<std::uint32_t> live, std::string dir, Clock clock,
                           Events& events)
    : inner_(std::move(inner)), instruments_(std::move(instruments)), live_(std::move(live)),
      clock_(std::move(clock)), events_(events) {
    for (const auto& [id, last_strategy] : paper) {
        if (live_.contains(id))
            throw std::invalid_argument("账户 " + std::to_string(id) + " 不能既是模拟又是实盘");
        Account a{.id = id,
                  .strategy_id = 0,
                  .sim = sim::Sim(instruments_, {}),
                  .path = path_of(dir, id),
                  .funding = {},
                  .open = {},
                  .done = {}};
        if (std::filesystem::exists(a.path))
            load(a, last_strategy);
        else
            save(a);
        accounts_.emplace(id, std::move(a));
    }
}

void PaperGateway::start(venues::EventSink& sink) {
    sink_ = &sink;
    inner_->start(*this);
}

void PaperGateway::send(const GatewayCmd& cmd) {
    if (accounts_.contains(cmd.account_id)) {
        commands_.push(cmd);
        inner_->post([this] {
            if (GatewayCmd c; commands_.try_pop(c))
                handle(accounts_.at(c.account_id), c);
        });
        return;
    }
    if (!live_.contains(cmd.account_id))
        throw std::invalid_argument("账户 " + std::to_string(cmd.account_id) +
                                    " 不在这个场所的配置里，命令没有发出");
    inner_->send(cmd);
}

void PaperGateway::assign(std::uint32_t account, std::uint32_t strategy, Money capital) {
    inner_->post([this, &a = accounts_.at(account), strategy, capital] {
        if (a.strategy_id == strategy)
            return;
        json detail = {{"from_strategy", a.strategy_id},
                       {"to_strategy", strategy},
                       {"cash", a.sim.cash()},
                       {"capital", capital}};
        const bool flat = std::ranges::all_of(
            instruments_, [&](const Instrument& i) { return a.sim.position(i.id) == 0; });
        a.strategy_id = strategy;
        if (flat) {
            a.sim.restore(capital, 0, 0, {});
            for (auto& [id, f] : a.funding) // 还没等到结果的那次结算，是上一个策略的持仓
                for (auto& [at, due] : f.held)
                    due.position = 0;
        } else {
            detail["why"] = "上一个策略留下了平不掉的零头，钱没有重置，还是 cash 这么多";
        }
        save(a);
        events_.add("paper", {.ts = clock_(),
                              .kind = flat ? "paper_reset" : "paper_not_reset",
                              .scope = scope_name(AdminCmd::Scope::Account, a.id),
                              .detail = std::move(detail)});
    });
}

// ---- 以下都在 io 线程上 ----

void PaperGateway::on_event(const Msg& msg) {
    sink_->on_event(msg); // 先把行情给出去，再给它引起的成交：core 看到的先后和因果一致
    if (auto* f = std::get_if<core::Funding>(&msg); f && f->settled == 2)
        return; // 启动时补的历史，是给策略预热用的，不记账
    std::vector<ExecReport> reports;
    if (auto* m = std::get_if<Bbo>(&msg)) {
        venue_ns_ = m->exch_ts;
        for (auto& [id, a] : accounts_) {
            capture_funding(a, m->recv_ts);
            a.sim.on_quote(m->instrument_id, {m->bid, m->ask}, m->recv_ts, reports);
            deliver(a, reports);
        }
        // 现货没有标记价格，盘口的中间价就是
        for (const auto& i : instruments_)
            if (i.id == m->instrument_id && i.kind == Kind::Spot)
                marked_.insert(i.id);
    } else if (auto* f = std::get_if<core::Funding>(&msg)) {
        if (f->exch_ts > 0) // Hyperliquid 的预测值不带时间，盘口带
            venue_ns_ = f->exch_ts;
        for (auto& [id, a] : accounts_) {
            capture_funding(a, f->recv_ts);
            if (f->mark > 0 && !f->settled)
                a.sim.set_mark(f->instrument_id, f->mark);
            settle_funding(a, *f);
        }
        if (f->mark > 0 && !f->settled)
            marked_.insert(f->instrument_id);
    } else if (auto* k = std::get_if<Kline>(&msg); k && k->liquidity > 0) {
        for (auto& [id, a] : accounts_)
            a.sim.set_pool(k->instrument_id, k->liquidity, k->gas_price_wei);
    }
}

void PaperGateway::handle(Account& a, const GatewayCmd& cmd) {
    const std::int64_t now = clock_();
    capture_funding(a, now);
    std::vector<ExecReport> reports;
    const OrderRequest& o = cmd.order;
    auto report = [&](const OrderRequest& order, OrderStatus status) {
        ExecReport r;
        r.ts_ns = now;
        r.cl_id = order.cl_id;
        r.instrument_id = order.instrument_id;
        r.side = order.side;
        r.status = status;
        return r;
    };
    switch (cmd.kind) {
    case GatewayCmd::Kind::New: {
        // 只减仓的单会加仓或翻面时，交易所不收。sim 没有这个概念，在这里拦
        const std::int64_t held = a.sim.position(o.instrument_id);
        if (o.reduce_only &&
            (o.side == Side::Buy ? held >= 0 || o.qty > -held : held <= 0 || o.qty > held)) {
            ExecReport r = report(o, OrderStatus::Rejected);
            r.reason = RejectReason::BadQty;
            reports.push_back(r);
            break;
        }
        if (a.done.contains(o.cl_id)) { // sim 只认得还挂着的单
            ExecReport r = report(o, OrderStatus::Rejected);
            r.reason = RejectReason::DuplicateId;
            reports.push_back(r);
            break;
        }
        a.sim.submit(o, now, reports);
        if (reports.back().status == OrderStatus::New) {
            a.open.emplace(o.cl_id, o);
            const sim::Bbo q = a.sim.bbo(o.instrument_id);
            if (o.kind == OrderKind::Ioc && q.ask > 0)
                a.sim.on_quote(o.instrument_id, q, now, reports);
        }
        break;
    }
    case GatewayCmd::Kind::Cancel:
        a.sim.cancel(o.cl_id, now, reports);
        break;
    case GatewayCmd::Kind::CancelAll:
        for (const auto& [id, order] : a.open)
            a.sim.cancel(id, now, reports);
        break;
    case GatewayCmd::Kind::Query:
        if (auto open = a.open.find(o.cl_id); open != a.open.end()) {
            reports.push_back(report(open->second, OrderStatus::New));
        } else if (auto done = a.done.find(o.cl_id); done != a.done.end()) {
            reports.push_back(done->second);
        } else {
            sink_->on_event(NotFound{.recv_ts = now,
                                     .cl_id = o.cl_id,
                                     .account_id = a.id,
                                     .instrument_id = o.instrument_id});
        }
        break;
    case GatewayCmd::Kind::Snapshot:
        snapshot(a, static_cast<std::int64_t>(o.cl_id));
        break;
    }
    deliver(a, reports);
}

void PaperGateway::snapshot(Account& a, std::int64_t request) {
    std::vector<PositionState> held;
    const std::int64_t now = clock_();
    for (const auto& i : instruments_) {
        const std::int64_t position = a.sim.position(i.id);
        if (position == 0)
            continue;
        // 刚重启，还没收到价格，权益算不出来。不回答，core 过一会儿会再要。
        // 按存盘时的旧价格算会让它以为突然亏了一大笔而停机
        if (!marked_.contains(i.id))
            return;
        held.push_back({.recv_ts = now,
                        .snapshot_id = request,
                        .account_id = a.id,
                        .instrument_id = i.id,
                        .position = position});
    }
    const Money equity = a.sim.equity();
    sink_->on_event(AccountState{.recv_ts = now,
                                 .snapshot_id = request,
                                 .account_id = a.id,
                                 .n_positions = static_cast<std::uint32_t>(held.size()),
                                 .wallet = equity, // 不分已实现和未实现，都算在一起
                                 .equity = equity});
    for (const auto& p : held)
        sink_->on_event(p);
}

// 结算消息可能过几分钟才来，那时的持仓已经不是结算时的了。所以一到点就把持仓记下来。
// 「下一次是什么时候」和记下来的持仓都存盘：进程停着的时候跨过了结算，重启后第一眼就能发现。
//
// 到没到点，看本机和交易所的钟里走得快的那个。只看本机的不行：它慢几十毫秒，到点后的第一条消息就已经在说
// 再下一次了，这一次会悄悄漏掉。
void PaperGateway::capture_funding(Account& a, std::int64_t now) {
    now = std::max(now, venue_ns_);
    bool changed = false;
    for (auto& [id, f] : a.funding) {
        if (f.next_ns > 0 && now >= f.next_ns) {
            f.held[f.next_ns] = {.position = a.sim.position(id), .since_ns = now};
            f.next_ns = 0;
            changed = true;
        }
        for (auto& [at, due] : f.held)
            if (due.position != 0 && !due.told && now - due.since_ns >= kFundingGiveUpNs) {
                due.told = true;
                events_.add(
                    "paper",
                    {.ts = now,
                     .kind = "funding_missed",
                     .scope = scope_name(AdminCmd::Scope::Account, a.id),
                     .detail = {{"instrument_id", id},
                                {"due_ns", at},
                                {"position", due.position},
                                {"why", "一直没有收到这次结算，模拟账户没有扣或收这笔钱"}}});
            }
    }
    if (changed)
        save(a);
}

void PaperGateway::settle_funding(Account& a, const core::Funding& m) {
    Funding& f = a.funding[m.instrument_id];
    if (!m.settled) {
        if (m.next_ns > std::max(m.recv_ts, venue_ns_) && m.next_ns != f.next_ns) {
            f.next_ns = m.next_ns;
            save(a);
        }
        return;
    }
    if (m.next_ns <= f.settled_ns)
        return; // 重发的
    std::int64_t position = a.sim.position(m.instrument_id);
    // 有的交易所实际结算比预告的整点晚几毫秒，所以找不晚于它的最近一次
    const auto end = f.held.upper_bound(m.next_ns);
    if (end != f.held.begin())
        position = std::prev(end)->second.position;
    f.held.erase(f.held.begin(), end);
    if (f.next_ns <= m.next_ns)
        f.next_ns = 0;
    f.settled_ns = m.next_ns;
    a.sim.on_funding(m.instrument_id, m.rate, m.mark, position);
    save(a);
}

void PaperGateway::deliver(Account& a, std::vector<ExecReport>& reports) {
    bool changed = false;
    for (const auto& r : reports) {
        if (!finished(r.status) || r.reason == RejectReason::UnknownOrder)
            continue; // 撤一张已经没了的单，不改变它原来的结局
        a.open.erase(r.cl_id);
        ExecReport last = r;
        last.fill_qty = last.fee = 0; // 成交只报一次，再问只告诉它结束了
        a.done[r.cl_id] = last;
        changed |= r.fill_qty != 0 || r.fee != 0; // 池子回滚也付了 gas
    }
    // ponytail: 整个清掉，不按先后淘汰。只有 core 对一张很老的单又问一次时才有区别，它不会
    if (a.done.size() > 100'000)
        a.done.clear();
    if (changed)
        save(a);
    for (const auto& r : reports)
        sink_->on_event(Exec{.recv_ts = clock_(), .account_id = a.id, .report = r});
    reports.clear();
}

// ---- 存盘 ----

void PaperGateway::save(const Account& a) const {
    json positions = json::array(), settlements = json::array();
    for (const auto& i : instruments_)
        if (std::int64_t p = a.sim.position(i.id); p != 0)
            positions.push_back({{"instrument_id", i.id}, {"position", p}});
    for (const auto& [id, f] : a.funding) {
        json held = json::array();
        for (const auto& [at, due] : f.held)
            held.push_back({{"at_ns", at}, {"position", due.position}});
        settlements.push_back({{"instrument_id", id},
                               {"settled_ns", f.settled_ns},
                               {"next_ns", f.next_ns},
                               {"held", held}});
    }
    json doc = {
        {"account_id", a.id},        {"strategy_id", a.strategy_id},    {"cash", a.sim.cash()},
        {"fees", a.sim.fees_paid()}, {"funding", a.sim.funding_paid()}, {"positions", positions},
        {"settlements", settlements}};
    try {
        write_atomically(a.path, doc.dump(2) + "\n");
    } catch (const std::exception& e) {
        // 接着跑的话，重启之后钱和持仓会退回去，而成交已经记进结果里了
        fatal("paper", e.what());
    }
}

void PaperGateway::load(Account& a, std::uint32_t last_strategy) {
    try {
        const json j = json::parse(read_all(a.path));
        if (j.at("account_id").get<std::uint32_t>() != a.id)
            throw std::runtime_error("账户号对不上");
        a.strategy_id = j.value("strategy_id", last_strategy); // 后来加的，以前的存盘里没有
        std::vector<sim::Sim::Holding> held;
        for (const auto& p : j.at("positions"))
            held.push_back({p.at("instrument_id"), p.at("position"), 0});
        a.sim.restore(j.at("cash"), j.at("fees"), j.at("funding"), held);
        for (const auto& s : j.at("settlements")) {
            Funding& f = a.funding[s.at("instrument_id")];
            f.settled_ns = s.at("settled_ns");
            f.next_ns = s.at("next_ns");
            for (const auto& h : s.at("held"))
                f.held[h.at("at_ns")] = {.position = h.at("position"), .since_ns = clock_()};
        }
    } catch (const std::exception& e) {
        throw std::runtime_error("模拟账户的存盘 " + a.path + " 用不了：" + e.what());
    }
}

} // namespace quant::trader

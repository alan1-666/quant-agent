#include "quant/oms/runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace quant::oms {

using namespace core;
using risk::CircuitState;
using risk::Reason;
using risk::Scope;

namespace {
AccountConfig checked(AccountConfig c) {
    std::string who = "账户 " + std::to_string(c.oms.account_id) + "：";
    // 0 在订单号里是「没有策略号」，和别的策略放在一个进程里会撞号
    if (c.oms.strategy_id == 0)
        throw std::invalid_argument(who + "策略号必须大于 0");
    if (c.oms.venue == Venue::None || c.instruments.empty())
        throw std::invalid_argument(who + "没有场所或品种");
    std::set<std::uint32_t> ids;
    for (const auto& i : c.instruments) {
        if (venue_from(i.venue) != c.oms.venue)
            throw std::invalid_argument(who + i.symbol + " 不是这个场所的品种");
        if (i.id == 0 || !ids.insert(i.id).second)
            throw std::invalid_argument(who + i.symbol + " 的品种号是 0 或者重复");
    }
    for (std::int64_t ns : {c.bar_ns, c.snapshot_every_ns, c.snapshot_confirm_ns, c.step_timeout_ns,
                            c.cancel_quiet_ns, c.oms.limits.stale_after_ns})
        if (ns <= 0)
            throw std::invalid_argument(who + "各项时间都必须大于 0");
    if (c.cancel_quiet_ns >= c.step_timeout_ns)
        throw std::invalid_argument(who + "撤单后的安静时间要小于每一步的超时");
    risk::validate(c.risk);
    c.oms.clamp_to_reduce = true;
    return c;
}
} // namespace

AccountRuntime::AccountRuntime(AccountConfig config, risk::Circuits& circuits,
                               risk::OrderWindow& venue_orders)
    : config_(checked(std::move(config))), circuits_(circuits),
      oms_(config_.instruments, config_.oms, &circuits, &venue_orders), marks_(config_.marks),
      disabled_(config_.disabled) {
    for (const auto& i : config_.instruments) {
        Book b;
        b.info = i;
        books_.push_back(std::move(b));
    }
}

AccountRuntime::Book* AccountRuntime::book(std::uint32_t id) {
    auto it =
        std::find_if(books_.begin(), books_.end(), [&](const Book& b) { return b.info.id == id; });
    return it == books_.end() ? nullptr : &*it;
}

void AccountRuntime::command(GatewayCmd::Kind kind, const OrderRequest& order,
                             std::vector<GatewayCmd>& out) {
    out.push_back(
        {.sent_ns = now_, .kind = kind, .account_id = config_.oms.account_id, .order = order});
}

void AccountRuntime::flush(std::vector<GatewayCmd>& out) {
    for (const auto& c : cmds_) {
        switch (c.kind) {
        case Command::Kind::New:
            command(GatewayCmd::Kind::New, c.order, out);
            break;
        case Command::Kind::Cancel:
            command(GatewayCmd::Kind::Cancel, c.order, out);
            break;
        case Command::Kind::Query:
            command(GatewayCmd::Kind::Query, c.order, out);
            break;
        }
    }
    cmds_.clear();
}

// ---- 重启恢复 ----

void AccountRuntime::start(std::int64_t now, std::vector<GatewayCmd>& out) {
    advance(now);
    started_ = true;
    phase_ = Phase::Reconciling;
    circuits_.set_automatic(Scope::Account, config_.oms.account_id, CircuitState::Halted,
                            Reason::Recovering, now_);
    if (disabled_)
        set_offline(disabled_, true);
    step_ = Step::Cancel;
    snapshot_waiting_ = false;
    recover(out);
}

void AccountRuntime::request_snapshot(std::vector<GatewayCmd>& out) {
    // 用时间当编号，重启前后也不会重复；同一时刻要两次就往后错 1 纳秒
    snapshot_asked_ns_ = std::max(snapshot_asked_ns_ + 1, now_);
    snapshot_waiting_ = true;
    next_snapshot_ns_ = now_ + config_.snapshot_every_ns;
    for (auto& b : books_)
        b.moved = false;
    OrderRequest request;
    request.cl_id = static_cast<std::uint64_t>(snapshot_asked_ns_);
    command(GatewayCmd::Kind::Snapshot, request, out);
}

// 撤单没有「全部撤完」的回执（本来就没有挂单时一条回报也不会来），所以用「安静了一段时间」当完成。
// 拉快照期间又来了回报，说明还有单在动，快照可能是动之前的，从撤单重来。
//
// 撤单没发出去时同样是安静的。所以场所不可用期间停在第一步、什么都不发，之前发出去的也当作丢了，
// 恢复之后从撤单重来。
void AccountRuntime::recover(std::vector<GatewayCmd>& out) {
    if (!venue_down_ && step_ == Step::Quiet &&
        now_ - std::max(step_ns_, last_exec_ns_) >= config_.cancel_quiet_ns) {
        step_ = Step::Snapshot;
        step_ns_ = now_;
        request_snapshot(out);
        return;
    }
    if (step_ != Step::Cancel) {
        bool timeout = now_ - step_ns_ >= config_.step_timeout_ns;
        bool moved = step_ == Step::Snapshot && last_exec_ns_ >= step_ns_;
        if (!venue_down_ && !timeout && !moved)
            return;
        ++counters_.recovery_retries;
        step_ = Step::Cancel;
        snapshot_waiting_ = false; // 之前要的快照，什么时候到都不用了
    }
    if (venue_down_)
        return;
    step_ = Step::Quiet;
    step_ns_ = now_;
    command(GatewayCmd::Kind::CancelAll, {}, out);
}

// ---- 行情 ----

void AccountRuntime::push_market(const Book& b) {
    // 盘口和标记价格取更旧的那个时间：任何一条流断了都算陈旧
    oms_.on_market(b.info.id, b.bid, b.ask, b.mark, std::min(b.bbo_ns, b.mark_ns));
}

void AccountRuntime::on_mark(Book& b, std::int64_t mark, std::int64_t ts) {
    // 两次快照之间，权益跟着标记价格走。价格乘数量是精确的，不会越加越偏
    if (b.mark > 0)
        equity_ += notional(mark - b.mark, b.info.price_exp, oms_.venue_position(b.info.id),
                            b.info.qty_exp);
    b.mark = mark;
    b.mark_ns = ts;
}

void AccountRuntime::on_bbo(const Bbo& m) {
    Book* b = book(m.instrument_id);
    if (!b)
        return;
    b->bid = m.bid;
    b->ask = m.ask;
    b->bbo_ns = m.recv_ts;
    // 现货没有标记价格，用盘口的中间价
    if (b->info.kind == Kind::Spot && m.bid > 0 && m.ask > 0)
        on_mark(*b, m.bid + (m.ask - m.bid) / 2, m.recv_ts);
    push_market(*b);
    oms_.on_equity(equity_);
}

// ---- 回报 ----

void AccountRuntime::on_exec(const Exec& m, std::vector<GatewayCmd>& out) {
    const ExecReport& r = m.report;
    if (phase_ == Phase::Reconciling) {
        // 上一个进程留下的单。持仓以之后的快照为准，这里只记「还有动静」
        last_exec_ns_ = now_;
        return;
    }
    Book* b = book(r.instrument_id);
    std::int64_t before = oms_.position(r.instrument_id);
    std::uint64_t rejected = oms_.counters().venue_rejects;
    oms_.on_report(r, now_, cmds_);
    flush(out);
    std::int64_t change = oms_.position(r.instrument_id) - before;

    bool fill = r.status == OrderStatus::Filled || r.status == OrderStatus::PartiallyFilled;
    if (change != 0) {
        equity_ +=
            notional(b->mark - r.fill_price, b->info.price_exp, change, b->info.qty_exp) - r.fee;
        oms_.on_equity(equity_);
        b->suspect_diff = 0; // 仓位变了，上一次的怀疑作废，见 reconcile
    } else if (fill) {
        // 有成交，但不是我们活着的单：重复回报、漏了东西，或者别人（守护进程、强平、人工）动了仓位。
        // 马上对一次账
        next_snapshot_ns_ = now_;
    }
    if (b && fill)
        b->moved = true;

    // 只挂单的单因为会立刻成交而被拒，是盘口动得快，不算异常
    if (oms_.counters().venue_rejects > rejected) {
        if (r.reason != RejectReason::WouldCross) {
            ++venue_rejects_;
            next_snapshot_ns_ = now_; // 也可能是仓位已经被别人动过了，同样马上对一次账
        }
    } else if (r.status != OrderStatus::Rejected) {
        venue_rejects_ = 0;
    }
}

// ---- 停用和下线 ----

// 借用熔断的「平仓」：马上吃单、不看再平衡阈值、不受别的账户的频率影响，平到交易所不收为止。
// 用自动状态而不是锁住的那个：重新启用时不需要人再恢复一次，也不会顺手放开亏损之类的熔断。
void AccountRuntime::set_offline(bool& flag, bool on) {
    flag = on;
    missed_.clear();
    pending_.open = assembling_.open = false;
    circuits_.set_automatic(Scope::Strategy, config_.oms.strategy_id,
                            disabled_ || retiring_ ? CircuitState::Flatten : CircuitState::Active,
                            Reason::StrategyOffline, now_);
}

bool AccountRuntime::retired() const {
    // 认不出的仓位平不掉，也不能当成没有：下线等于把账户从名单上划掉，以后没人再管它。
    // 留着，对账会停机告警，等人把品种加回配置，或者去交易所平掉
    if (!retiring_ || phase_ == Phase::Reconciling || foreign_position_ != 0)
        return false;
    return std::all_of(books_.begin(), books_.end(), [&](const Book& b) {
        std::int64_t held = std::llabs(oms_.venue_position(b.info.id));
        return !oms_.live_order_state(b.info.id) &&
               (held == 0 || (b.mark > 0 && notional(b.mark, b.info.price_exp, held,
                                                     b.info.qty_exp) < b.info.min_notional));
    });
}

// ---- 目标 ----

// 策略说过、但我们没执行的目标不能就这么忘掉：约定是「没设的品种视为不变」，所以只在变化时才输出的
// 策略以为它已经生效，不会再说第二遍。离场信号要是正好落在断线期间，仓位就会一直留着没人管。
void AccountRuntime::miss(const TargetGroup& g) {
    for (const auto& t : g.items)
        missed_[t.instrument_id] = t.weight;
}

// 把欠着的补进这一组：这一组没提到的品种，策略要的还是上次说的那个。
void AccountRuntime::repay(TargetGroup& g) {
    for (const auto& t : g.items)
        missed_.erase(t.instrument_id);
    for (const auto& [id, weight] : missed_)
        g.items.push_back({.bar_close_ns = g.bar_close_ns,
                           .strategy_id = config_.oms.strategy_id,
                           .instrument_id = id,
                           .index = static_cast<std::uint32_t>(g.items.size()),
                           .weight = weight});
    missed_.clear();
}

void AccountRuntime::on_target(const TargetWeight& t) {
    if (disabled_ || retiring_)
        return;
    const Book* b = book(t.instrument_id);
    bool valid = b && t.n > 0 && t.n <= books_.size() && std::isfinite(t.weight) &&
                 std::abs(t.weight) <= 1.0 && (b->info.kind == Kind::Perp || t.weight >= 0.0);
    TargetGroup& g = assembling_;
    if (t.index == 0 || !g.open || t.bar_close_ns != g.bar_close_ns) {
        if (g.open && !g.bad)
            ++counters_.bad_targets; // 上一组没收齐
        g.start(t.bar_close_ns, t.n);
    }
    if (g.bad)
        return;
    bool repeated = std::any_of(g.items.begin(), g.items.end(), [&](const TargetWeight& x) {
        return x.instrument_id == t.instrument_id;
    });
    if (!valid || repeated || t.index != g.items.size() || t.n != g.n) {
        // 一条不对，整组不要：只执行一半的目标比不执行更糟。每组只计一次
        ++counters_.bad_targets;
        g.bad = true;
        return;
    }
    g.items.push_back(t);
    if (g.items.size() < g.n)
        return;
    g.open = false; // 收齐了
    if (g.bar_close_ns < last_bar_ns_) {
        ++counters_.late_targets;
        return;
    }
    last_bar_ns_ = g.bar_close_ns;
    if (pending_.open) // 还没执行的上一组被替换，但这一组没提到的品种要留着
        miss(pending_);
    repay(g);
    std::swap(pending_, g); // 太晚了的，apply_target 不会执行
    pending_.open = true;
    g.open = false;
}

// 收齐的目标在这里才交给 Oms。恢复没做完，或者有品种还没有行情（Oms 没法换算数量），就先放着，
// 放过一根 K 线的周期就作废。
void AccountRuntime::apply_target() {
    if (!pending_.open || phase_ == Phase::Reconciling)
        return;
    if (now_ - pending_.bar_close_ns > config_.bar_ns) {
        // 不按它下单：断线刚恢复时，策略可能还有更新的话没说完。记下来，等它追上
        ++counters_.late_targets;
        miss(pending_);
        pending_.open = false;
        return;
    }
    for (const auto& t : pending_.items)
        if (!book(t.instrument_id)->ready())
            return;
    if (phase_ == Phase::WaitingTarget) {
        phase_ = Phase::Active;
        circuits_.set_automatic(Scope::Account, config_.oms.account_id, CircuitState::Active,
                                Reason::Recovering, now_);
    }
    for (const auto& t : pending_.items)
        oms_.on_target(t.instrument_id, t.weight, now_, cmds_);
    pending_.open = false;
}

// ---- 快照和对账 ----

void AccountRuntime::on_snapshot(const Snapshot& s) {
    // 不是当前这次请求的回答：晚到的旧快照，或者恢复已经从撤单重来了
    if (!snapshot_waiting_ || s.account.snapshot_id != snapshot_asked_ns_) {
        ++counters_.late_snapshots;
        return;
    }
    for (auto p = s.positions.begin(); p != s.positions.end(); ++p)
        if (std::any_of(s.positions.begin(), p,
                        [&](const auto& q) { return q.instrument_id == p->instrument_id; })) {
            // 双向持仓模式下同一个品种会有两条，加起来不等于我们理解的持仓
            ++counters_.bad_snapshots;
            return;
        }
    snapshot_waiting_ = false;
    equity_ = s.account.equity;
    maint_margin_ = s.account.maint_margin;
    foreign_position_ = 0;
    for (auto& b : books_)
        b.snap_position = b.liq_price = 0;
    for (const auto& p : s.positions) {
        if (Book* b = book(p.instrument_id)) {
            b->snap_position = p.position;
            b->liq_price = p.liq_price;
        } else if (auto left = config_.leftovers.find(p.instrument_id);
                   p.position != 0 &&
                   (left == config_.leftovers.end() || left->second != p.position)) {
            // 账户是策略独占的，我们也从不下这个品种的单，所以不存在「在途」，一次就算数
            foreign_position_ = p.position;
            foreign_instrument_ = p.instrument_id;
        }
    }
    if (phase_ == Phase::Reconciling) {
        for (auto& b : books_) {
            oms_.adopt(b.info.id, b.snap_position);
            b.suspect_diff = 0;
        }
        venue_rejects_ = 0;
        phase_ = Phase::WaitingTarget;
        circuits_.set_automatic(Scope::Account, config_.oms.account_id, CircuitState::ReduceOnly,
                                Reason::Recovering, now_);
    } else {
        reconcile();
    }
    oms_.on_equity(equity_);
}

// 快照（REST）和成交回报（推送）走两条路，到的先后不定，所以直接相减会误报。判定分两层：
//   1. 只在「安静」的时候比：这个品种没有活着的单，而且从要快照到现在没有收到过成交。
//      成交总是发生在一张活着的单上，它的回报没到之前这张单在我们这里一直是活的，
//      所以快照里多出来的在途成交，都会被这一条挡掉。
//   2. 两次快照差额相同且不为 0，第二次是至少 snapshot_confirm_ns 之后才要的，中间持仓也没有变过，
//      才算数。挡的是交易所那边的快照本身慢半拍：刚成交完，REST 返回的还是旧持仓，过几秒就对了。
//      隔得太近的两份是同一次慢。中间成交过就从头数：每笔数量相同时，两笔成交各慢一次，
//      差额也相同，那不是同一个差异。
// 只看成交，不看发单：被拒的、没成交就撤掉的单不改变持仓。要是它们也算动静，仓位被别人平掉之后，
// 我们发的平仓单张张被拒，就会一直把对账打断，永远确认不了。
// 已经确认的差额要变成另一个数，也要走同样的两次：平仓是按它算数量的。
void AccountRuntime::reconcile() {
    bool skipped = false;
    for (auto& b : books_) {
        if (oms_.live_order_state(b.info.id) || b.moved) {
            skipped = true;
            continue;
        }
        std::int64_t diff = b.snap_position - oms_.position(b.info.id);
        if (diff != b.suspect_diff) {
            b.suspect_diff = diff;
            b.suspect_ns = now_;
        }
        const std::int64_t again = b.suspect_ns + config_.snapshot_confirm_ns;
        if (diff == 0 || snapshot_asked_ns_ >= again) {
            oms_.set_venue_diff(b.info.id, diff);
        } else {
            next_snapshot_ns_ = std::min(next_snapshot_ns_, again); // 不等定时的那次，尽快再看
            skipped = true;
        }
    }
    counters_.reconcile_skipped_in_a_row = skipped ? counters_.reconcile_skipped_in_a_row + 1 : 0;
}

// ---- 实时风控 ----

void AccountRuntime::evaluate(std::int64_t now) {
    advance(now);
    if (phase_ == Phase::Reconciling)
        return; // 权益和持仓都还没有
    marks_.update(now_, equity_);
    risk::Facts f;
    f.equity = equity_;
    f.marks = marks_;
    f.maint_margin = maint_margin_;
    f.trapped = trapped_;
    f.venue_rejects = venue_rejects_;
    auto unknown = oms_.oldest_unknown(now_);
    f.unknown_age_ns = unknown.age_ns;
    f.unknown_instrument = unknown.instrument_id;
    f.reconcile_diff = foreign_position_;
    f.diff_instrument = foreign_position_ ? foreign_instrument_ : 0;
    for (const auto& b : books_) {
        // 对不上时按交易所那边的持仓算离强平多远，否则本地是 0、交易所还有仓位时没人盯着
        std::int64_t position = oms_.venue_position(b.info.id);
        if (std::int64_t diff = oms_.venue_diff(b.info.id); diff != 0 && f.reconcile_diff == 0) {
            f.reconcile_diff = diff;
            f.diff_instrument = b.info.id;
        }
        // 强平价是按快照里的持仓算的，方向变了就不能再用，等下一次快照
        bool same_side = (position > 0) == (b.snap_position > 0);
        if (position == 0 || b.snap_position == 0 || !same_side || b.liq_price <= 0 || b.mark <= 0)
            continue;
        // 已经越过强平价时距离是 0
        std::int64_t d =
            risk::ratio(position > 0 ? b.mark - b.liq_price : b.liq_price - b.mark, b.mark);
        if (d < f.liq_distance) {
            f.liq_distance = d;
            f.liq_instrument = b.info.id;
        }
    }
    triggers_.clear();
    risk::evaluate(config_.risk, f, triggers_);
    for (const auto& t : triggers_) {
        std::uint32_t id = t.scope == Scope::Strategy ? config_.oms.strategy_id
                           : t.scope == Scope::Account
                               ? config_.oms.account_id
                               : static_cast<std::uint32_t>(config_.oms.venue);
        circuits_.escalate(id, t, now_);
        // 计数清零：否则人工恢复之后会立刻再降，而降级期间发不出单，计数永远没有机会归零
        if (t.reason == Reason::VenueRejects)
            venue_rejects_ = 0;
    }
}

void AccountRuntime::settle(std::vector<GatewayCmd>& out) {
    if (!started_)
        return;
    if (phase_ == Phase::Reconciling) {
        recover(out);
        return;
    }
    evaluate(now_); // 先看风控再动手
    apply_target();
    oms_.on_timer(now_, cmds_);
    flush(out);
    if (venue_down_) {
        snapshot_waiting_ = false; // 不可用期间什么都不发，之前要的也当作丢了
        return;
    }
    if (!snapshot_waiting_) {
        if (now_ >= next_snapshot_ns_)
            request_snapshot(out);
    } else if (now_ - snapshot_asked_ns_ >= config_.step_timeout_ns) {
        // 同一时刻只有一份在路上，回来了或者超时了才要下一份。回答只认最近一次的编号，没回来就再要，
        // 等于让在途的那份作废：整个账户被别人平掉时，成交和拒单一笔接一笔，要得比答得快，
        // 就一份都用不上，整个账户的对账和权益都停在那里
        ++counters_.snapshot_timeouts;
        request_snapshot(out);
    }
}

// ---- 入口 ----

void AccountRuntime::on(const Msg& msg, std::vector<GatewayCmd>& out) {
    const std::uint32_t account = config_.oms.account_id, strategy = config_.oms.strategy_id;
    if (auto* bbo = std::get_if<Bbo>(&msg)) {
        advance(bbo->recv_ts);
        on_bbo(*bbo);
        return; // 行情只更新数字，动作等 Tick
    }
    if (auto* funding = std::get_if<Funding>(&msg)) {
        advance(funding->recv_ts);
        // 结算消息里的 mark 是结算那一刻的价格，晚几分钟才到，不是现在的标记价格。拿它重算权益，
        // 会让风控看到一笔早就不存在的亏损，触发的熔断还要人来解
        if (Book* b = book(funding->instrument_id); b && funding->mark > 0 && !funding->settled) {
            on_mark(*b, funding->mark, funding->recv_ts);
            push_market(*b);
            oms_.on_equity(equity_);
        }
        return;
    }
    if (auto* status = std::get_if<MdStatus>(&msg)) {
        if (status->venue != config_.oms.venue)
            return;
        advance(status->recv_ts);
        oms_.on_md_status(status->instrument_id, status->state);
        if (status->instrument_id == 0) {
            bool down = status->state == MdStatus::State::Unavailable;
            if (venue_down_ && !down)
                next_snapshot_ns_ = now_; // 断线期间可能漏了成交，马上对一次账
            venue_down_ = down;
        }
    } else if (auto* exec = std::get_if<Exec>(&msg)) {
        if (exec->account_id != account)
            return;
        advance(exec->recv_ts);
        evaluate(now_); // 成交之后 Oms 可能紧接着下一张单，先把风控算到最新
        on_exec(*exec, out);
    } else if (auto* missing = std::get_if<NotFound>(&msg)) {
        if (missing->account_id != account || phase_ == Phase::Reconciling)
            return;
        advance(missing->recv_ts);
        evaluate(now_);
        oms_.on_not_found(missing->cl_id, now_, cmds_);
        flush(out);
    } else if (auto* head = std::get_if<AccountState>(&msg)) {
        if (head->account_id != account)
            return;
        advance(head->recv_ts);
        if (snapshot_.open)
            ++counters_.bad_snapshots; // 上一份没收齐
        snapshot_.open = true;
        snapshot_.account = *head;
        snapshot_.positions.clear();
    } else if (auto* pos = std::get_if<PositionState>(&msg)) {
        if (pos->account_id != account)
            return;
        advance(pos->recv_ts);
        if (!snapshot_.open || pos->snapshot_id != snapshot_.account.snapshot_id) {
            ++counters_.bad_snapshots;
            snapshot_.open = false;
            return;
        }
        snapshot_.positions.push_back(*pos);
    } else if (auto* target = std::get_if<TargetWeight>(&msg)) {
        if (target->strategy_id != strategy)
            return;
        on_target(*target); // 没带到达时间，用最近一条消息的时间
    } else if (auto* st = std::get_if<StrategyStatus>(&msg)) {
        if (st->strategy_id != strategy)
            return;
        advance(st->ts);
        // 出错的状态一直留到重新加载成功：没重新加载就人工恢复，会马上再降
        if (st->state == StrategyStatus::State::Trapped) {
            trapped_ = true;
            missed_.clear(); // 重新加载的是新实例，不记得自己说过什么
        } else if (st->state == StrategyStatus::State::Loaded) {
            trapped_ = false;
            if (!missed_.empty()) { // 断线补回来的线跑完了，它最后要的样子就是现在要的
                pending_.start(now_, 0);
                repay(pending_);
            }
        } else if (st->state == StrategyStatus::State::Unloaded) {
            set_offline(retiring_, true);
        }
    } else if (auto* tick = std::get_if<Tick>(&msg)) {
        advance(tick->now_ns);
    } else if (auto* cmd = std::get_if<AdminCmd>(&msg)) {
        advance(cmd->ts); // 熔断状态已经由 Desk 改好，这里只是马上照着执行
        if (cmd->scope == Scope::Strategy && cmd->scope_id == strategy) {
            if (cmd->kind == AdminCmd::Kind::DisableStrategy)
                set_offline(disabled_, true);
            else if (cmd->kind == AdminCmd::Kind::EnableStrategy)
                set_offline(disabled_, false);
        }
    } else {
        return;
    }
    if (snapshot_.open && snapshot_.positions.size() >= snapshot_.account.n_positions) {
        snapshot_.open = false;
        on_snapshot(snapshot_);
    }
    settle(out);
}

// ---- Desk ----

Desk::Desk(std::vector<AccountConfig> accounts) {
    std::unordered_map<Venue, std::int64_t> lengths;
    for (const auto& a : accounts) {
        // 同一家场所的几个账户窗口长度不同时取最长的，只会数多、不会数少
        auto& length = lengths[a.oms.venue];
        length = std::max(length, a.oms.rate_window_ns);
    }
    for (const auto& [venue, length] : lengths)
        windows_[venue] = std::make_unique<risk::OrderWindow>(length);
    for (auto& a : accounts)
        insert(std::move(a));
}

AccountRuntime& Desk::insert(AccountConfig a) {
    for (const auto& other : accounts_)
        if (other->config().oms.account_id == a.oms.account_id ||
            other->config().oms.strategy_id == a.oms.strategy_id)
            throw std::invalid_argument("账户号或策略号重复：每个策略独占一个账户");
    auto& window = windows_[a.oms.venue];
    if (!window)
        window = std::make_unique<risk::OrderWindow>(a.oms.rate_window_ns);
    return *accounts_.emplace_back(
        std::make_unique<AccountRuntime>(std::move(a), circuits_, *window));
}

void Desk::add(AccountConfig config, std::int64_t now, std::vector<GatewayCmd>& out) {
    // ponytail: 计数窗口在第一个账户进来时就定了长度。真要每个账户不同，得让窗口能变长
    if (auto it = windows_.find(config.oms.venue);
        it != windows_.end() && config.oms.rate_window_ns > it->second->length_ns())
        throw std::invalid_argument("后加的账户，下单频率的窗口不能比同场所已有的长");
    AccountRuntime& a = insert(std::move(config));
    for (const auto& [key, m] : last_status_)
        a.on(m, out);
    for (const auto& [id, m] : last_bbo_)
        a.on(m, out);
    for (const auto& [id, m] : last_mark_)
        a.on(m, out);
    a.start(now, out);
}

void Desk::start(std::int64_t now, std::vector<GatewayCmd>& out) {
    for (auto& a : accounts_)
        a->start(now, out);
}

AccountRuntime& Desk::account(std::uint32_t id) {
    for (auto& a : accounts_)
        if (a->config().oms.account_id == id)
            return *a;
    throw std::out_of_range("没有账户 " + std::to_string(id));
}

bool Desk::has(Scope scope, std::uint32_t id) const {
    if (scope == Scope::All)
        return id == 0; // 一个账户都没有时也能先停下来
    return std::any_of(accounts_.begin(), accounts_.end(), [&](const auto& a) {
        const Config& c = a->config().oms;
        switch (scope) {
        case Scope::All:
            break;
        case Scope::Venue:
            return id == static_cast<std::uint32_t>(c.venue);
        case Scope::Account:
            return id == c.account_id;
        case Scope::Strategy:
            return id == c.strategy_id;
        }
        return false;
    });
}

void Desk::on(const Msg& msg, std::vector<GatewayCmd>& out) {
    if (auto* cmd = std::get_if<AdminCmd>(&msg)) {
        bool toggle = cmd->kind == AdminCmd::Kind::EnableStrategy ||
                      cmd->kind == AdminCmd::Kind::DisableStrategy;
        if (!has(cmd->scope, cmd->scope_id) || (toggle && cmd->scope != Scope::Strategy)) {
            ++bad_admin_cmds_;
            return;
        }
        // 峰值不会自己降下来。不重置的话，回撤停机以后怎么恢复都会马上又锁上。别的原因的锁不动它：
        // 恢复一次断线不该顺手把已经亏掉的一笔勾销。要在 on_admin 之前看，它会清掉原因
        if (cmd->kind == AdminCmd::Kind::Resume && cmd->scope == Scope::Strategy &&
            circuits_.tripped(cmd->scope, cmd->scope_id, Reason::Drawdown))
            for (auto& a : accounts_)
                if (a->config().oms.strategy_id == cmd->scope_id)
                    a->reset_peak();
        circuits_.on_admin(*cmd);
        // 恢复之后，原因还成立的要先降回去，再让任何账户动手。否则恢复一家场所时，
        // 第一个账户会赶在第二个账户把场所重新降级之前发出加仓单
        for (auto& a : accounts_)
            a->evaluate(cmd->ts);
    } else if (auto* status = std::get_if<MdStatus>(&msg)) {
        last_status_[{status->venue, status->instrument_id}] = *status;
        circuits_.on_md_status(*status);
    } else if (auto* bbo = std::get_if<Bbo>(&msg)) {
        last_bbo_[bbo->instrument_id] = *bbo;
    } else if (auto* funding = std::get_if<Funding>(&msg);
               funding && funding->mark > 0 && !funding->settled) {
        last_mark_[funding->instrument_id] = *funding;
    }
    // ponytail: 每条消息都问一遍每个账户。账户上百个以后，按品种和账户建索引。
    for (auto& a : accounts_)
        a->on(msg, out);
    std::erase_if(accounts_, [&](const auto& a) {
        if (!a->retired())
            return false;
        // 这个策略号和账户号以后还会再用，自己进出的状态不能留给下一个
        const Config& c = a->config().oms;
        circuits_.set_automatic(Scope::Strategy, c.strategy_id, CircuitState::Active,
                                Reason::StrategyOffline, a->now());
        circuits_.set_automatic(Scope::Account, c.account_id, CircuitState::Active,
                                Reason::Recovering, a->now());
        Unloaded u{.strategy_id = c.strategy_id,
                   .account_id = c.account_id,
                   .leftovers = a->config().leftovers};
        for (const auto& i : a->config().instruments)
            if (std::int64_t held = a->oms().venue_position(i.id); held != 0)
                u.leftovers[i.id] = held;
            else
                u.leftovers.erase(i.id);
        unloaded_.push_back(std::move(u));
        return true;
    });
}

} // namespace quant::oms

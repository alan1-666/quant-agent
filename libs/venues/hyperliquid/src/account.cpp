#include "account.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "quant/core/clock.hpp"

namespace quant::venues::hyperliquid {

using core::ExecReport;
using core::GatewayCmd;
using core::Instrument;
using core::mono_now_ns;
using core::OrderKind;
using core::OrderRequest;
using core::OrderStatus;
using core::RejectReason;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kMsNs = 1'000'000;
constexpr std::int64_t kOrderLifeMs = 5'000;             // 单子发出后这么久没被受理就作废
constexpr std::int64_t kWaitMs = 3'000;                  // 排队超过这么久价格就过时了，不如不发
constexpr std::int64_t kLandMarginMs = 2'000;            // 过期之后再等一会儿：查询的节点可能慢半拍
constexpr std::int64_t kCancelAllSlowNs = 1'500'000'000; // core 等 2 秒没动静就当作撤完了
constexpr std::int64_t kResyncOverlapMs = 60'000;        // 比发现断线的最长时间（20 秒）留得更宽
// 动作额度（按地址，每成交 1 USDC 加 1 次）剩这么多就只许减仓，留着撤单和平仓
constexpr std::int64_t kActionReserve = 200;
constexpr std::int64_t kDeadManRetryNs = 600 * kSecond; // 交易所不让设死人开关时，隔这么久再试

std::int64_t now_ms() {
    return core::utc_now_ns() / kMsNs;
}

// 没有配置的品种也要让 core 看见有持仓。最高位置 1，不会和 instruments.json 里的编号撞上。
std::uint32_t foreign_id(const Universe& u, const std::string& coin) {
    return 0x80000000u | u.at(coin).asset;
}

} // namespace

std::string subscribe(const char* type, const char* key, std::string_view value,
                      const char* interval) {
    nlohmann::ordered_json s{{"type", type}, {key, value}};
    if (interval)
        s["interval"] = interval;
    return nlohmann::ordered_json{{"method", "subscribe"}, {"subscription", s}}.dump();
}

AccountLink::AccountLink(Context& ctx, const Account& account)
    : ctx_(ctx), account_(account),
      client_(ctx.io, ctx.tls, ctx.config.client, ctx.throttle, &account, &ctx.metrics.client),
      start_ms_(now_ms()), good_ms_(start_ms_) {}

void AccountLink::stop() {
    // 不撤单也不取消死人开关：进程走了，交易所会按时把挂单撤掉
    client_.stop();
    ws_.reset();
}

void AccountLink::log(const std::string& text) const {
    ctx_.log("hyperliquid 账户 " + std::to_string(account_.account_id) + "：" + text);
}

void AccountLink::emit(const ExecReport& report) {
    ctx_.emit(core::Exec{
        .recv_ts = core::utc_now_ns(), .account_id = account_.account_id, .report = report});
}
void AccountLink::emit(const Order& o, OrderStatus status, RejectReason reason) {
    emit({.ts_ns = core::utc_now_ns(),
          .cl_id = o.req.cl_id,
          .instrument_id = o.req.instrument_id,
          .status = status,
          .reason = reason,
          .side = o.req.side});
}

// ---- 连接 ----

void AccountLink::verify() {
    std::vector<std::string> coins;
    for (const auto& i : ctx_.config.market.instruments)
        coins.push_back(i.symbol);
    verifying_ = true;
    client_.verify(std::move(coins), [this](Result<Nothing> r) {
        verifying_ = false;
        if (r.ok()) {
            verified_ = true;
            return connect();
        }
        log(r.error);
        if (r.status == Status::Refused) {
            // 设置不对就不碰这个账户，等人改好再重启。场所一直是 Unavailable，core 不会发单
            refused_ = true;
            ctx_.metrics.accounts_refused += 1;
        }
        verify_at_ = mono_now_ns() + 5 * kSecond;
    });
}

void AccountLink::connect() {
    net::WsConfig config{.endpoint = ctx_.config.client.api, .target = "/ws"};
    ws_ = std::make_unique<net::WsClient>(
        ctx_.io, ctx_.tls, config,
        net::WsHandlers{.on_open =
                            [this](std::uint32_t conn) {
                                if (conn > 1)
                                    ctx_.metrics.private_reconnects += 1;
                                conn_ = conn;
                                pending_ = {"orderUpdates", "userFills"};
                                ping_at_ = mono_now_ns() + kPingNs;
                                subscribe_pending();
                            },
                        .on_frame = [this](std::uint32_t, std::int64_t,
                                           std::string_view frame) { on_frame(frame); },
                        .on_close =
                            [this](std::uint32_t conn, const std::string& reason) {
                                log("私有推送断开：" + reason);
                                if (conn != conn_)
                                    return; // 没连上的那次，本来就是断的
                                conn_ = 0;
                                subscribed_ = synced_ = false;
                                resync_at_ = INT64_MAX;
                                ctx_.changed();
                            }});
}

void AccountLink::subscribe_pending() {
    subscribe_at_ = mono_now_ns() + kResubscribeNs;
    for (const auto& type : pending_)
        (void)ws_->send(
            conn_, subscribe(type.c_str(), "user", evm::to_hex(account_.query_address().bytes)));
}

void AccountLink::on_frame(std::string_view text) {
    PrivateFrame f;
    try {
        f = parser_.frame(text, client_.universe());
    } catch (const ParseError& e) {
        // 看不懂的这一条里可能有成交，改用 REST 补一遍
        ctx_.metrics.parse_errors += 1;
        log(std::string("私有推送：") + e.what());
        synced_ = false;
        resync_at_ = mono_now_ns() + kSecond;
        return ctx_.changed();
    }
    switch (f.kind) {
    case PrivateFrame::Kind::Orders:
        for (const auto& u : f.orders)
            on_update(u);
        break;
    case PrivateFrame::Kind::Fills:
        // 订阅时给的旧成交（快照）也一样处理：已经报过的会被去掉，启动之前的不报
        for (const auto& fill : f.fills)
            on_fill(fill);
        break;
    case PrivateFrame::Kind::Ack:
        pending_.erase(f.channel);
        if (pending_.empty() && !subscribed_) {
            subscribed_ = true;
            resync();
        }
        break;
    case PrivateFrame::Kind::Pong:
        break;
    case PrivateFrame::Kind::Error:
        log("订阅出错：" + f.channel);
        break;
    }
}

// 推送里的快照实测只有最近 30 笔，不够补断线期间的，所以用 REST 按时间拉。
// 先订阅再拉，中间不会有漏掉的一段；重叠的按成交编号去掉。
void AccountLink::resync() {
    synced_ = false;
    resync_at_ = INT64_MAX;
    const std::uint64_t round = ++sync_round_;
    client_.fills_since(good_ms_ - kResyncOverlapMs, // 第一次会拉到启动之前的，on_fill 会去掉
                        [this, round](Result<std::vector<Fill>> r) {
                            if (round != sync_round_ || !subscribed_)
                                return;
                            if (!r.ok()) {
                                log("补查成交失败：" + r.error);
                                resync_at_ = mono_now_ns() + kSecond;
                                return;
                            }
                            for (const auto& f : r.value)
                                on_fill(f);
                            for (std::uint64_t id : live_)
                                if (Order& o = orders_.at(id);
                                    o.stage == Stage::Open || o.stage == Stage::Unknown)
                                    o.refresh_at = 0;
                            synced_ = true;
                            ctx_.changed();
                        });
}

// ---- 命令 ----

void AccountLink::handle(const GatewayCmd& cmd) {
    switch (cmd.kind) {
    case GatewayCmd::Kind::New:
        return on_new(cmd.order);
    case GatewayCmd::Kind::Cancel:
        return on_cancel(cmd.order);
    case GatewayCmd::Kind::Query:
        return on_query(cmd.order);
    case GatewayCmd::Kind::CancelAll: {
        for (std::uint64_t id : std::vector(live_.begin(), live_.end()))
            if (Order& o = orders_.at(id); o.stage == Stage::Waiting)
                finish(o, {.status = OrderStatus::Canceled});
        if (!cancel_all_)
            cancel_all_since_ = mono_now_ns();
        cancel_all_ = true;
        return run_cancel_all();
    }
    case GatewayCmd::Kind::Snapshot:
        snapshot_id_ = static_cast<std::int64_t>(cmd.order.cl_id);
        return run_snapshot();
    }
}

AccountLink::Order& AccountLink::add(const OrderRequest& req) {
    live_.insert(req.cl_id);
    return orders_
        .emplace(req.cl_id, Order{.req = req, .time_ms = now_ms(), .since_ns = mono_now_ns()})
        .first->second;
}
AccountLink::Order* AccountLink::find(std::uint64_t cl_id) {
    auto it = orders_.find(cl_id);
    return it == orders_.end() ? nullptr : &it->second;
}

void AccountLink::on_new(OrderRequest r) {
    const Instrument* in = ctx_.by_id(r.instrument_id);
    auto reject = [&](RejectReason reason, const char* why) {
        log("本地拒单 " + std::to_string(r.cl_id) + "：" + why);
        emit(Order{.req = r}, OrderStatus::Rejected, reason);
    };
    if (!in)
        return reject(RejectReason::UnknownInstrument, "没有这个品种");
    if (find(r.cl_id))
        return reject(RejectReason::DuplicateId, "订单号用过了");
    // 格子按这张单自己的价格现算。refdata 里的 tick 是生成那天的，价格跨过 10 的幂就不对了。
    // IOC 的价格是保护价，不是报价：往里收到格子上，只会更严。拒掉的话，熔断以后仓位平不掉。
    if (r.kind == OrderKind::Ioc && r.price > 0) {
        const std::int64_t tick = price_tick(r.price, in->price_exp);
        r.price = r.side == core::Side::Buy ? core::floor_to_step(r.price, tick)
                                            : core::ceil_to_step(r.price, tick);
    }
    if (r.price <= 0 || r.price % price_tick(r.price, in->price_exp) != 0)
        return reject(RejectReason::BadPrice, "价格不合规则（最多 5 位有效数字，整数除外）");
    if (r.qty <= 0 || r.qty % in->lot != 0)
        return reject(RejectReason::BadQty, "数量不是最小单位的整数倍");
    // 只减仓的单不在本地查最小金额：官方文档没写例外，第三方文档说正好平完可以更小，交给交易所判断
    try {
        if (core::notional(r.price, in->price_exp, r.qty, in->qty_exp) < in->min_notional &&
            !r.reduce_only)
            return reject(RejectReason::BelowMinNotional, "金额太小");
    } catch (const std::overflow_error&) {
        return reject(RejectReason::BadQty, "金额太大");
    }
    if (!ready() || cancel_all_)
        return reject(RejectReason::None, "账户还没准备好，或者正在全撤");
    if (actions_left_ < kActionReserve && !r.reduce_only)
        return reject(RejectReason::None, "这个地址的动作额度快用完了，只许减仓");

    add(r);
    if (r.kind == OrderKind::Ioc || dead_man_ok())
        return submit(r.cl_id);
    // 挂在簿上的单必须先有死人开关兜底
    waiting_.push_back(r.cl_id);
    arm_dead_man();
}

void AccountLink::submit(std::uint64_t cl_id) {
    Order& o = orders_.at(cl_id);
    if (o.stage != Stage::Waiting)
        return; // 等的时候已经撤了
    const Instrument& in = *ctx_.by_id(o.req.instrument_id);
    o.expires_ms = now_ms() + kOrderLifeMs;
    client_.place(
        {WireOrder{.asset = client_.universe().at(in.symbol).asset,
                   .buy = o.req.side == core::Side::Buy,
                   .price = wire_number(o.req.price, in.price_exp),
                   .size = wire_number(o.req.qty, in.qty_exp),
                   .reduce_only = o.req.reduce_only,
                   .ioc = o.req.kind == OrderKind::Ioc,
                   .cl_id = cl_id}},
        o.expires_ms, [this, cl_id](Result<ExchangeReply> r) { on_placed(cl_id, r); },
        [this, cl_id] {
            Order& order = orders_.at(cl_id);
            if (order.stage != Stage::Waiting)
                return false;
            order.stage = Stage::InFlight;
            return true;
        },
        o.since_ns);
}

void AccountLink::on_placed(std::uint64_t cl_id, const Result<ExchangeReply>& r) {
    Order& o = orders_.at(cl_id);
    if (o.stage == Stage::Done)
        return; // 推送比这个回答先到，已经有结果了
    if (r.ok() && r.value.statuses[0].kind == ExchangeReply::Status::Kind::Filled) {
        // 这是结束时一共成交多少的准数，推送里算出来的只是上限。每一笔的价格和手续费等成交推送
        const auto total = core::parse_fixed(r.value.statuses[0].total_sz,
                                             ctx_.by_id(o.req.instrument_id)->qty_exp);
        if (total && *total > 0) {
            o.gone = *total;
            o.shrunk = 0;
            return finish(o, o.final.value_or(Final{.status = OrderStatus::Canceled}));
        }
    }
    if (o.final)
        return;
    const std::string id = std::to_string(cl_id);
    switch (r.status) {
    case Status::NotSent:
        log("没发出去 " + id + "：" + r.error);
        return finish(o, {.status = o.cancel ? OrderStatus::Canceled : OrderStatus::Rejected});
    case Status::Refused:
        log("被拒 " + id + "：" + r.error);
        return finish(o, {.status = OrderStatus::Rejected, .reason = reject_reason(r.error)});
    case Status::Unknown:
        break;
    case Status::Ok: {
        const auto& s = r.value.statuses.at(0);
        using Kind = ExchangeReply::Status::Kind;
        if (s.kind == Kind::Resting)
            return opened(o);
        if (s.kind == Kind::Error) {
            // 吃单没有对手盘：对我们来说是 IOC 到期，不是拒单
            if (s.error.find("could not immediately match") != s.error.npos)
                return finish(o, {.status = OrderStatus::Canceled});
            log("被拒 " + id + "：" + s.error);
            return finish(o, {.status = OrderStatus::Rejected, .reason = reject_reason(s.error)});
        }
        break;
    }
    }
    // 不知道对方收没收到。不重发、不发回报，等推送，或者等 core 来查
    log("结果不明 " + id + "：" + (r.error.empty() ? "回答看不懂" : r.error));
    if (o.stage == Stage::InFlight)
        o.stage = Stage::Unknown;
    if (o.cancel)
        send_cancel(o);
}

void AccountLink::on_cancel(const OrderRequest& r) {
    Order* o = find(r.cl_id);
    if (!o || o->stage == Stage::Done) {
        // 没见过的单（多半是上一次运行留下的）只能靠 CancelAll 撤
        emit(o ? *o : Order{.req = r}, OrderStatus::Rejected, RejectReason::UnknownOrder);
        return;
    }
    if (o->stage == Stage::Waiting)
        return finish(*o, {.status = OrderStatus::Canceled});
    o->cancel = true;
    // 下单还没有回答时先不撤：两条连接，撤单可能先到，交易所会说没有这张单
    if (o->stage != Stage::InFlight)
        send_cancel(*o);
}

void AccountLink::send_cancel(Order& o) {
    if (o.canceling)
        return;
    o.canceling = true;
    const std::uint64_t cl_id = o.req.cl_id;
    const Instrument& in = *ctx_.by_id(o.req.instrument_id);
    client_.cancel(client_.universe().at(in.symbol).asset, cl_id,
                   [this, cl_id](Result<ExchangeReply> r) {
                       Order& order = orders_.at(cl_id);
                       order.canceling = false;
                       if (order.stage == Stage::Done)
                           return;
                       const std::int64_t now = mono_now_ns();
                       if (!r.ok()) {
                           // 撤单可以重复做，一直撤到有结论
                           log("撤单没成功 " + std::to_string(cl_id) + "，1 秒后再撤：" + r.error);
                           order.cancel_at = now + kSecond;
                           return;
                       }
                       if (r.value.statuses[0].kind == ExchangeReply::Status::Kind::Error) {
                           if (order.stage == Stage::Unknown && may_still_land(order)) {
                               order.cancel_at = now + kSecond; // 单子可能还在路上
                               return;
                           }
                           // 单子已经不在了：成交了，或者早就撤了。真正的结果另外查
                           order.cancel = false;
                           order.refresh_at = now + kSecond / 2;
                           return emit(order, OrderStatus::Rejected, RejectReason::UnknownOrder);
                       }
                       // 正常情况下推送马上就到。没到就自己去查，还在的话再撤一次
                       order.refresh_at = now + 2 * kSecond;
                       order.cancel_at = now + 5 * kSecond;
                   });
}

bool AccountLink::may_still_land(const Order& o) const {
    return ctx_.chain_ms <= o.expires_ms + kLandMarginMs;
}

void AccountLink::on_query(const OrderRequest& r) {
    Order* o = find(r.cl_id);
    if (o && o->stage == Stage::Done) {
        // 能走到这里说明 core 没收到最终状态，按理不会发生。成交不能再报一遍，会重复记账
        log("查一张已经报过结果的单 " + std::to_string(r.cl_id));
        if (o->final)
            emit(*o, o->final->status, o->final->reason);
        return;
    }
    if (!o) {
        if (!ctx_.by_id(r.instrument_id))
            return ctx_.emit(core::NotFound{.recv_ts = core::utc_now_ns(),
                                            .cl_id = r.cl_id,
                                            .account_id = account_.account_id,
                                            .instrument_id = r.instrument_id});
        o = &add(r); // 上一次运行时下的单
        o->stage = Stage::Unknown;
        o->time_ms = 0; // 命令里只保证有编号和品种，委托的内容查到了再填
    }
    o->asked = true;
    refresh(*o);
}

void AccountLink::refresh(Order& o) {
    if (!verified_) {
        o.refresh_at = mono_now_ns() + kSecond;
        return;
    }
    if (o.refreshing || o.stage == Stage::Waiting)
        return; // 还在排队的，很快会有结果
    o.refreshing = true;
    o.refresh_at = INT64_MAX;
    const std::uint64_t cl_id = o.req.cl_id;
    client_.order_status(
        cl_id, [this, cl_id, landable = may_still_land(o)](Result<std::optional<OrderUpdate>> r) {
            Order& order = orders_.at(cl_id);
            order.refreshing = false;
            if (order.stage == Stage::Done)
                return;
            if (!r.ok()) {
                log("查单失败 " + std::to_string(cl_id) + "：" + r.error);
                order.refresh_at = mono_now_ns() + kSecond;
                return;
            }
            if (r.value) {
                const auto& u = *r.value;
                if (order.time_ms == 0) {
                    order.time_ms = u.order.time_ms;
                    order.req.side = u.order.side;
                    order.req.price = u.order.price;
                    order.req.qty = u.order.qty;
                    order.req.reduce_only = u.order.reduce_only;
                }
                on_update(u);
                if (order.stage != Stage::Done && order.missing() > 0)
                    fetch_fills(order);
                return;
            }
            // 交易所没有这张单。但它可能还在路上：过期之前不能说没有，否则 core
            // 会再下一张，变成两张
            if (landable) {
                order.refresh_at = mono_now_ns() + kSecond;
                return;
            }
            if (!order.asked)
                return; // 等 core 来问
            done(order);
            ctx_.emit(core::NotFound{.recv_ts = core::utc_now_ns(),
                                     .cl_id = cl_id,
                                     .account_id = account_.account_id,
                                     .instrument_id = order.req.instrument_id});
        });
}

// 把缺的成交补来。只减仓的单，缺的可能根本不是成交，见 Order::gone。
// 从知道数量变少起，等交易所又走了 2 秒再去查，还是没有，就认定是被缩掉的。
void AccountLink::fetch_fills(Order& o) {
    const std::uint64_t cl_id = o.req.cl_id;
    const bool conclusive = o.req.reduce_only && ctx_.chain_ms >= o.gone_ms + kLandMarginMs;
    client_.fills_since(
        std::max<std::int64_t>(o.time_ms - 60'000, 1), // 本机的钟可能比交易所快一点
        [this, cl_id, conclusive, gone = o.gone](Result<std::vector<Fill>> r) {
            if (r.ok())
                for (const auto& f : r.value)
                    on_fill(f);
            Order& order = orders_.at(cl_id);
            if (order.stage == Stage::Done || order.missing() <= 0)
                return;
            if (r.ok() && conclusive && order.gone == gone) {
                log("只减仓的单 " + std::to_string(cl_id) + " 被交易所缩小了，少掉的不是成交");
                order.shrunk = order.gone - order.filled;
                return settle(order);
            }
            log("成交还没收齐 " + std::to_string(cl_id) + "，2 秒后再查 " + r.error);
            order.refresh_at = mono_now_ns() + 2 * kSecond;
        });
}

// ---- 回报 ----

void AccountLink::on_update(const OrderUpdate& u) {
    Order* o = find(u.order.cl_id);
    // 不是我们这次运行下的单，core 也不认识。它的成交会从 on_fill 报出去
    if (!o || o->stage == Stage::Done || o->final)
        return;
    if (o->time_ms == 0) { // 正在查它是什么单，推送里的不全，过一会儿再查一遍
        o->refresh_at = std::min(o->refresh_at, mono_now_ns() + kSecond);
        return;
    }
    const std::int64_t gone = u.order.qty - u.order.remaining;
    auto know = [&] {
        o->gone = gone;
        o->gone_ms = std::max(u.status_ms, ctx_.chain_ms);
    };
    if (u.state == OrderUpdate::State::Open) {
        if (gone > o->gone) // 查单可能比推送旧，不往回退
            know();
        opened(*o);
        if (o->missing() > 0 && o->refresh_at == INT64_MAX)
            o->refresh_at = mono_now_ns() + kSecond;
        return;
    }
    if (u.state == OrderUpdate::State::Rejected || u.reason != RejectReason::None)
        log("交易所结束了 " + std::to_string(o->req.cl_id) + "：" + u.status);
    know();
    o->shrunk = 0; // 挂着的时候认定的不算数，结束时重新核一遍
    finish(*o, {.status = u.state == OrderUpdate::State::Rejected ? OrderStatus::Rejected
                                                                  : OrderStatus::Canceled,
                .reason = u.reason});
}

void AccountLink::on_fill(const Fill& f) {
    Order* o = f.cl_id ? find(*f.cl_id) : nullptr;
    // 启动之前的成交，持仓快照里已经有了。除非 core 正在查那张单
    if (!o && f.time_ms < start_ms_)
        return;
    if (o && o->time_ms == 0) { // 还不知道委托多少，分不出是不是全部成交。查到之后会一起补
        o->refresh_at = std::min(o->refresh_at, mono_now_ns() + kSecond);
        return;
    }
    if (!seen_.emplace(f.time_ms, f.tid, f.oid).second)
        return;
    if (!f.fee_in_usdc)
        log("成交 " + std::to_string(f.tid) + " 的手续费不是 USDC，金额按原数字报");
    const Instrument* in = ctx_.by_coin(f.coin);
    ExecReport r{.ts_ns = f.time_ms * kMsNs,
                 // 手工下的单、强平、自动减仓没有我们的编号，填 0，core 会马上对账
                 .cl_id = f.cl_id.value_or(0),
                 .instrument_id = in ? in->id : foreign_id(client_.universe(), f.coin),
                 .status = OrderStatus::PartiallyFilled,
                 .side = f.side,
                 .is_maker = f.maker,
                 .fill_price = f.price,
                 .fill_qty = f.qty,
                 .fee = f.fee};
    if (!o || o->stage == Stage::Done) {
        log("收到没有对应订单的成交 " + std::to_string(f.tid));
        return emit(r);
    }
    o->filled += f.qty;
    o->reported = true;
    o->asked = false;
    if (o->stage != Stage::Open)
        o->stage = Stage::Open;
    if (o->filled >= o->req.qty) {
        r.status = OrderStatus::Filled;
        done(*o);
        return emit(r);
    }
    emit(r);
    settle(*o);
}

void AccountLink::opened(Order& o) {
    o.stage = Stage::Open;
    // core 问了就一定要答，哪怕以前报过
    if (!o.reported || o.asked) {
        o.reported = true;
        o.asked = false;
        emit(o, OrderStatus::New);
    }
    if (o.cancel)
        send_cancel(o);
}

void AccountLink::finish(Order& o, Final final) {
    o.final = final;
    settle(o);
}

// 状态和成交走的是两种推送。先收齐成交再报结束，否则 core 会以为少成交了。
void AccountLink::settle(Order& o) {
    if (!o.final)
        return;
    if (o.missing() > 0) {
        if (o.refresh_at == INT64_MAX)
            o.refresh_at = mono_now_ns() + kSecond;
        return;
    }
    done(o);
    emit(o, o.final->status, o.final->reason);
}

void AccountLink::done(Order& o) {
    o.stage = Stage::Done;
    live_.erase(o.req.cl_id);
}

// ---- 全撤和快照 ----

void AccountLink::run_cancel_all() {
    if (!verified_ || canceling_all_) {
        cancel_all_again_ = true;
        return;
    }
    // 还在路上的单，列挂单时看不见，之后才落到簿上。有这样的单就要再来一遍
    const bool landing = std::ranges::any_of(live_, [&](std::uint64_t id) {
        const Order& o = orders_.at(id);
        return o.stage == Stage::InFlight || (o.stage == Stage::Unknown && may_still_land(o));
    });
    canceling_all_ = true;
    cancel_all_again_ = false;
    client_.cancel_all([this, landing](Result<Nothing> r) {
        canceling_all_ = false;
        const std::int64_t now = mono_now_ns();
        if (r.ok() && !landing && !cancel_all_again_) {
            cancel_all_ = false;
            cancel_all_failures_ = 0;
            for (std::uint64_t id : live_) // 撤销的推送没来的，自己去查
                orders_.at(id).refresh_at = std::min(orders_.at(id).refresh_at, now + kSecond);
            if (std::exchange(cancel_all_overdue_, false))
                ctx_.changed();
            return;
        }
        if (!r.ok()) {
            log("全撤没成功，过一会儿再来：" + r.error);
            if (!std::exchange(cancel_all_overdue_, true))
                ctx_.changed();
        }
        // 一直失败就越等越久，最多 4 秒：它排在所有请求前面，猛试会把限频额度占光
        cancel_all_failures_ = r.ok() ? 0 : std::min(cancel_all_failures_ + 1, 4);
        cancel_all_at_ = now + (kSecond / 4 << std::max(cancel_all_failures_, 1));
    });
}

void AccountLink::run_snapshot() {
    if (!verified_ || snapshotting_)
        return;
    snapshotting_ = true;
    client_.account([this, id = *snapshot_id_](Result<AccountSnapshot> r) {
        snapshotting_ = false;
        // 有不支持的持仓时不能照常给：逐仓的维持保证金不在里面，风控会算错
        if (std::string why = r.ok() ? r.value.problem() : r.error; !why.empty()) {
            log("拉账户快照失败，1 秒后再来：" + why);
            snapshot_at_ = mono_now_ns() + kSecond;
            return;
        }
        if (id != *snapshot_id_) {
            snapshot_at_ = 0; // 等的时候又来了新的请求，这一份不是它要的
            return;
        }
        snapshot_id_.reset();
        const std::int64_t now = core::utc_now_ns();
        const auto& a = r.value;
        ctx_.emit(core::AccountState{.exch_ts = a.time_ms * kMsNs,
                                     .recv_ts = now,
                                     .snapshot_id = id,
                                     .account_id = account_.account_id,
                                     .n_positions = static_cast<std::uint32_t>(a.positions.size()),
                                     .wallet = a.wallet,
                                     .equity = a.equity,
                                     .maint_margin = a.maint_margin});
        for (const auto& p : a.positions) {
            const Instrument* in = ctx_.by_coin(p.coin);
            ctx_.emit(core::PositionState{.recv_ts = now,
                                          .snapshot_id = id,
                                          .account_id = account_.account_id,
                                          .instrument_id =
                                              in ? in->id : foreign_id(client_.universe(), p.coin),
                                          .position = p.qty,
                                          .entry_price = p.entry_price,
                                          .liq_price = p.liq_price});
        }
    });
}

// ---- 死人开关 ----

bool AccountLink::dead_man_ok() const {
    return dead_man_waived_ || dead_man_ms_ - now_ms() > ctx_.dead_man_ms / 4;
}

void AccountLink::arm_dead_man() {
    if (dead_man_busy_)
        return;
    dead_man_busy_ = true;
    const std::int64_t until = now_ms() + ctx_.dead_man_ms;
    client_.schedule_cancel(until, [this, until](Result<Nothing> r) {
        dead_man_busy_ = false;
        dead_man_at_ = mono_now_ns() + ctx_.dead_man_ms * kMsNs / 12;
        if (r.ok()) {
            dead_man_ms_ = until;
            if (std::exchange(dead_man_waived_, false))
                ctx_.metrics.without_dead_man -= 1;
        } else {
            log("死人开关没设上：" + r.error);
            // 只有交易所说成交量不够、不让设，才照配置放行，过 10 分钟再试。限频、编号不对之类的
            // 是临时的，不能因为碰上一次，之后就一直没有死人开关
            if (r.status == Status::Refused && ctx_.config.allow_without_dead_man &&
                r.error.find("volume") != r.error.npos) {
                log("配置允许没有死人开关也挂单，继续");
                if (!std::exchange(dead_man_waived_, true))
                    ctx_.metrics.without_dead_man += 1;
                dead_man_at_ = mono_now_ns() + kDeadManRetryNs;
            }
        }
        for (std::uint64_t id : std::exchange(waiting_, {})) {
            if (dead_man_ok())
                submit(id);
            else if (Order& o = orders_.at(id); o.stage == Stage::Waiting)
                finish(o, {.status = OrderStatus::Rejected});
        }
    });
}

// 只在有挂单的时候续：每次续期都占用这个地址的动作额度。每 20 秒一次，一直续的话一天是 4320 次，
// 起步的 1 万次额度两天多就没了。
void AccountLink::keep_dead_man(std::int64_t mono_ns) {
    if (dead_man_busy_ || mono_ns < dead_man_at_)
        return;
    const std::int64_t left = dead_man_ms_ - now_ms();
    const bool resting = std::ranges::any_of(live_, [&](std::uint64_t id) {
        const Order& o = orders_.at(id);
        return o.req.kind == OrderKind::PostOnly && o.time_ms != 0; // 0：还没查到是什么单
    });
    if (resting && left < ctx_.dead_man_ms * 2 / 3)
        return arm_dead_man();
    if (dead_man_ms_ == 0 || resting || left >= ctx_.dead_man_ms / 4)
        return;
    if (left <= 0) { // 已经触发过了，没有可取消的
        dead_man_ms_ = 0;
        return;
    }
    // 没有挂单了就取消：触发一次算一次，官方一天只给 10 次
    dead_man_busy_ = true;
    client_.schedule_cancel({}, [this](Result<Nothing> r) {
        dead_man_busy_ = false;
        dead_man_at_ = mono_now_ns() + ctx_.dead_man_ms * kMsNs / 12;
        if (r.ok())
            dead_man_ms_ = 0;
        else
            log("取消死人开关失败：" + r.error);
        if (!waiting_.empty())
            arm_dead_man(); // 取消的路上又来了新单
    });
}

void AccountLink::check_quota() {
    client_.actions_left([this](Result<std::int64_t> r) {
        if (!r.ok())
            return log("查动作额度失败：" + r.error);
        if (r.value < kActionReserve && actions_left_ >= kActionReserve)
            log("动作额度只剩 " + std::to_string(r.value) + " 次，从现在起只许减仓");
        actions_left_ = r.value;
    });
}

// ---- 定时 ----

void AccountLink::tick(std::int64_t mono) {
    if (!verified_) {
        if (!verifying_ && !refused_ && mono >= verify_at_)
            verify();
        return;
    }
    if (conn_ != 0 && mono >= ping_at_) {
        ping_at_ = mono + kPingNs;
        (void)ws_->send(conn_, kPing);
    }
    if (conn_ != 0 && !pending_.empty() && mono >= subscribe_at_)
        subscribe_pending();
    if (subscribed_ && mono >= resync_at_)
        resync();
    if (subscribed_ && synced_)
        good_ms_ = now_ms();
    if (mono >= quota_at_) {
        quota_at_ = mono + 60 * kSecond;
        check_quota();
    }
    if (cancel_all_) {
        if (!canceling_all_ && mono >= cancel_all_at_)
            run_cancel_all();
        // 撤得太慢时 core 会误以为撤完了，所以先报不可用，撤完再报恢复，让它重来
        if (cancel_all_ && mono - cancel_all_since_ > kCancelAllSlowNs &&
            !std::exchange(cancel_all_overdue_, true))
            ctx_.changed();
    }
    if (snapshot_id_ && mono >= snapshot_at_)
        run_snapshot();
    keep_dead_man(mono);
    for (std::uint64_t id : std::vector(live_.begin(), live_.end())) {
        Order& o = orders_.at(id);
        if (o.stage == Stage::Waiting && now_ms() - o.time_ms > kWaitMs) {
            log("排队太久，不发了 " + std::to_string(id));
            finish(o, {.status = OrderStatus::Rejected});
            continue;
        }
        if (o.refresh_at <= mono)
            refresh(o);
        if (o.cancel && o.stage != Stage::InFlight && o.stage != Stage::Done && mono >= o.cancel_at)
            send_cancel(o);
    }
}

} // namespace quant::venues::hyperliquid

#include "quant/venues/hyperliquid/parse.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simdjson.h>

namespace quant::venues::hyperliquid {

using core::Instrument;
using core::Kline;
using core::Money;
using core::RejectReason;
using core::Side;
using simdjson::dom::element;

namespace {

constexpr std::string_view kTag = "0x7175616e74000001"; // "quant"，最后的 1 是版本
constexpr std::int64_t kMsNs = 1'000'000;
constexpr std::int64_t kHourNs = 3'600'000'000'000;
constexpr std::int64_t kMaxMs = 4'102'444'800'000; // 2100 年。乘成纳秒不会溢出

[[noreturn]] void fail(const std::string& what) {
    throw ParseError("Hyperliquid 的数据不对：" + what);
}

std::string_view str(const element& e, const char* key) {
    return e[key].get_string();
}

std::int64_t fixed(std::string_view text, int exp, const char* what) {
    auto v = core::parse_fixed(text, exp);
    if (!v)
        fail(std::string(what) + " 不是合法的数，或者小数位太多");
    return *v;
}
std::int64_t positive(std::string_view text, int exp, const char* what) {
    const std::int64_t v = fixed(text, exp, what);
    if (v <= 0)
        fail(std::string(what) + " 必须大于 0");
    return v;
}
std::int64_t not_negative(std::string_view text, int exp, const char* what) {
    const std::int64_t v = fixed(text, exp, what);
    if (v < 0)
        fail(std::string(what) + " 是负数");
    return v;
}
// 交易所算出来的数位数不定，四舍五入到 exp 位（一半时远离 0）。
std::int64_t rounded(std::string_view text, int exp, const char* what) {
    const std::size_t keep = text.find('.') == text.npos
                                 ? text.npos
                                 : text.find('.') + 1 + static_cast<std::size_t>(exp);
    if (keep >= text.size())
        return fixed(text, exp, what);
    const std::string_view tail = text.substr(keep);
    if (!std::ranges::all_of(tail, [](char c) { return c >= '0' && c <= '9'; }))
        fail(std::string(what) + " 不是合法的数");
    std::int64_t v = fixed(text.substr(0, keep), exp, what);
    if (tail[0] >= '5' && __builtin_add_overflow(v, text[0] == '-' ? -1 : 1, &v))
        fail(std::string(what) + " 太大");
    return v;
}
std::int64_t millis(const element& e, const char* key) {
    const std::int64_t ms = e[key].get_int64();
    if (ms <= 0 || ms > kMaxMs)
        fail(std::string(key) + " 不是合理的时间");
    return ms;
}
Side side_of(std::string_view s) {
    if (s != "B" && s != "A")
        fail("方向既不是 B 也不是 A");
    return s == "B" ? Side::Buy : Side::Sell;
}

Kline kline(const element& e, const Instrument& in, std::int64_t recv_ts) {
    if (str(e, "i") != "1m" || str(e, "s") != in.symbol)
        fail("K 线的品种或周期不对");
    const std::int64_t open_ms = millis(e, "t");
    if (open_ms % 60'000 != 0 || millis(e, "T") != open_ms + 59'999)
        fail("K 线不在整分钟上");
    Kline k;
    k.recv_ts = recv_ts;
    k.open_time_ns = open_ms * kMsNs;
    k.instrument_id = in.id;
    k.open = positive(str(e, "o"), in.price_exp, "开盘价");
    k.high = positive(str(e, "h"), in.price_exp, "最高价");
    k.low = positive(str(e, "l"), in.price_exp, "最低价");
    k.close = positive(str(e, "c"), in.price_exp, "收盘价");
    k.volume = rounded(str(e, "v"), in.qty_exp, "成交量");
    if (k.high < std::max(k.open, k.close) || k.low > std::min(k.open, k.close) || k.volume < 0)
        fail("K 线的高低价或成交量不合理");
    return k;
}

struct StatusRule {
    std::string_view status;
    OrderUpdate::State state;
    RejectReason reason;
};
constexpr StatusRule kStatuses[] = {
    {"open", OrderUpdate::State::Open, RejectReason::None},
    {"filled", OrderUpdate::State::Filled, RejectReason::None},
    // 吃单一点都没成交，官方叫「拒单」；对我们来说是 IOC 的剩余部分过期，不算场所拒单
    {"iocCancelRejected", OrderUpdate::State::Canceled, RejectReason::None},
    {"scheduledCancel", OrderUpdate::State::Canceled, RejectReason::None},
    {"marginCanceled", OrderUpdate::State::Canceled, RejectReason::InsufficientFunds},
    {"badAloPxRejected", OrderUpdate::State::Rejected, RejectReason::WouldCross},
    {"tickRejected", OrderUpdate::State::Rejected, RejectReason::BadPrice},
    {"minTradeNtlRejected", OrderUpdate::State::Rejected, RejectReason::BelowMinNotional},
    {"perpMarginRejected", OrderUpdate::State::Rejected, RejectReason::InsufficientFunds},
};
void classify(OrderUpdate& u) {
    for (const auto& r : kStatuses)
        if (r.status == u.status) {
            u.state = r.state;
            u.reason = r.reason;
            return;
        }
    // 官方的状态还有二十来种，名字都以这两个词结尾。例外是 triggered，只有条件单才有，我们不下
    if (u.status.ends_with("anceled"))
        u.state = OrderUpdate::State::Canceled;
    else if (u.status.ends_with("ejected"))
        u.state = OrderUpdate::State::Rejected;
    else
        fail("不认识的订单状态 " + u.status.substr(0, 40));
}

std::optional<std::string_view> cloid(const element& e) {
    std::string_view s;
    if (e["cloid"].get(s) != simdjson::SUCCESS) // 没有这个字段，或者是 null
        return {};
    return s;
}

// 其他交易区（xyz:NVDA）和现货（@107）不在 universe 里，返回空
const Coin* coin_of(const Universe& u, std::string_view name) {
    auto it = u.find(name);
    return it == u.end() ? nullptr : &it->second;
}

// 不带我们编号的返回空，其余字段一概不看：不能因为别人的单长得怪就把整帧丢掉。
std::optional<OrderUpdate> order_update(const element& e, const Universe& universe) {
    const element o = e["order"];
    const auto text = cloid(o);
    const auto cl_id = text ? cl_id_of(*text) : std::nullopt;
    if (!cl_id)
        return {};
    OrderUpdate u;
    u.order.cl_id = *cl_id;
    u.order.coin = str(o, "coin");
    u.status = str(e, "status");
    u.status_ms = millis(e, "statusTimestamp");
    const Coin* c = coin_of(universe, u.order.coin);
    if (!c)
        fail("我们的单在一个不认识的品种上");
    u.order.oid = o["oid"].get_uint64();
    if (o["reduceOnly"].get(u.order.reduce_only) != simdjson::SUCCESS)
        u.order.reduce_only = false;
    u.order.side = side_of(str(o, "side"));
    u.order.price = positive(str(o, "limitPx"), kPerpPriceDecimals - c->sz_decimals, "委托价");
    u.order.qty = positive(str(o, "origSz"), c->sz_decimals, "委托数量");
    u.order.remaining = not_negative(str(o, "sz"), c->sz_decimals, "剩余数量");
    if (u.order.remaining > u.order.qty)
        fail("剩余数量比委托数量还大");
    u.order.time_ms = millis(o, "timestamp");
    classify(u);
    return u;
}

std::optional<Fill> fill_of(const element& e, const Universe& universe) {
    Fill f;
    f.coin = str(e, "coin");
    const Coin* c = coin_of(universe, f.coin);
    if (!c)
        return {};
    f.oid = e["oid"].get_uint64();
    f.tid = e["tid"].get_uint64();
    if (auto id = cloid(e)) {
        f.cl_id = cl_id_of(*id);
        f.foreign = !f.cl_id;
    }
    f.side = side_of(str(e, "side"));
    f.maker = !e["crossed"].get_bool().value();
    f.price = positive(str(e, "px"), kPerpPriceDecimals - c->sz_decimals, "成交价");
    f.qty = positive(str(e, "sz"), c->sz_decimals, "成交数量");
    f.fee = rounded(str(e, "fee"), core::kMoneyExp, "手续费");
    f.fee_in_usdc = str(e, "feeToken") == "USDC";
    f.time_ms = millis(e, "time");
    return f;
}

} // namespace

std::int64_t price_tick(std::int64_t raw, int price_exp) {
    const std::int64_t whole = core::pow10(price_exp);
    std::int64_t tick = 1;
    for (std::int64_t v = raw; v >= 100'000 && tick < whole; v /= 10)
        tick *= 10;
    return tick;
}

std::string wire_number(std::int64_t raw, int exp) {
    std::string s = core::format_fixed(raw, exp);
    if (exp > 0) {
        s.erase(s.find_last_not_of('0') + 1);
        if (s.back() == '.')
            s.pop_back();
    }
    return s;
}

std::string cloid_of(std::uint64_t cl_id) {
    char low[17];
    std::snprintf(low, sizeof low, "%016llx", static_cast<unsigned long long>(cl_id));
    return std::string(kTag) + low;
}

std::optional<std::uint64_t> cl_id_of(std::string_view cloid) {
    if (cloid.size() != 34 || !cloid.starts_with(kTag))
        return {};
    std::uint64_t v = 0;
    for (char c : cloid.substr(kTag.size())) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0)
            return {};
        v = v << 4 | static_cast<std::uint64_t>(digit);
    }
    return v;
}

// ---- 行情 ----

struct MarketParser::Json {
    simdjson::dom::parser parser;
};
struct AccountParser::Json {
    simdjson::dom::parser parser;
    // simdjson 的错误换成我们的：调用方不用知道底下用的什么库
    template <class F> auto run(std::string_view text, F f) {
        if (text.empty())
            fail("空报文"); // simdjson 会拿空指针去 memcpy
        try {
            return f(element(parser.parse(text.data(), text.size())));
        } catch (const simdjson::simdjson_error& e) {
            fail(e.what());
        }
    }
};

MarketParser::MarketParser(std::vector<Instrument> instruments)
    : instruments_(std::move(instruments)), json_(std::make_unique<Json>()) {}
MarketParser::~MarketParser() = default;

const Instrument& MarketParser::find(std::string_view coin) const {
    // 品种只有几个，挨个比比查表快
    for (const auto& i : instruments_)
        if (i.symbol == coin)
            return i;
    fail("收到没有订阅的品种");
}

MarketFrame MarketParser::parse(std::int64_t recv_ts, std::string_view frame) {
    if (frame.empty())
        fail("空报文"); // simdjson 会拿空指针去 memcpy
    try {
        const element root = json_->parser.parse(frame.data(), frame.size());
        const std::string_view channel = str(root, "channel");
        MarketFrame out;
        if (channel == "bbo") {
            const element d = root["data"];
            const Instrument& in = find(str(d, "coin"));
            out.exch_ms = millis(d, "time");
            const element bid = d["bbo"].at(0), ask = d["bbo"].at(1);
            if (bid.is_null() || ask.is_null()) {
                out.kind = MarketFrame::Kind::Empty;
                return out;
            }
            core::Bbo b;
            b.exch_ts = out.exch_ms * kMsNs;
            b.recv_ts = recv_ts;
            b.instrument_id = in.id;
            b.bid = positive(str(bid, "px"), in.price_exp, "买一价");
            b.bid_qty = positive(str(bid, "sz"), in.qty_exp, "买一量");
            b.ask = positive(str(ask, "px"), in.price_exp, "卖一价");
            b.ask_qty = positive(str(ask, "sz"), in.qty_exp, "卖一量");
            if (b.bid >= b.ask)
                fail("买一不低于卖一");
            out.kind = MarketFrame::Kind::Bbo;
            out.msg = b;
        } else if (channel == "activeAssetCtx") {
            const element d = root["data"], ctx = d["ctx"];
            const Instrument& in = find(str(d, "coin"));
            core::Funding f;
            f.recv_ts = recv_ts;
            f.instrument_id = in.id;
            f.mark = positive(str(ctx, "markPx"), in.price_exp, "标记价格");
            f.index = positive(str(ctx, "oraclePx"), in.price_exp, "预言机价格");
            f.rate = rounded(str(ctx, "funding"), core::kMoneyExp, "资金费率");
            f.next_ns = (recv_ts / kHourNs + 1) * kHourNs; // 每个整点结算
            out.kind = MarketFrame::Kind::Funding;
            out.msg = f;
        } else if (channel == "candle") {
            const element d = root["data"];
            out.kind = MarketFrame::Kind::Candle;
            const core::Kline k = kline(d, find(str(d, "s")), recv_ts);
            out.exch_ms = k.open_time_ns / kMsNs;
            out.msg = k;
        } else if (channel == "subscriptionResponse") {
            out.kind = MarketFrame::Kind::Ack;
            const element sub = root["data"]["subscription"];
            out.channel = std::string(str(sub, "type")) + "/" + std::string(str(sub, "coin"));
        } else if (channel == "pong") {
            out.kind = MarketFrame::Kind::Pong;
        } else if (channel == "error") {
            out.kind = MarketFrame::Kind::Error;
            out.error = std::string(str(root, "data")).substr(0, 300);
        } else {
            fail("不认识的频道 " + std::string(channel.substr(0, 40)));
        }
        return out;
    } catch (const simdjson::simdjson_error& e) {
        fail(e.what());
    }
}

// ---- 账户 ----

AccountParser::AccountParser() : json_(std::make_unique<Json>()) {}
AccountParser::~AccountParser() = default;

PrivateFrame AccountParser::frame(std::string_view text, const Universe& universe) {
    return json_->run(text, [&](const element& root) {
        PrivateFrame out;
        const std::string_view channel = str(root, "channel");
        if (channel == "orderUpdates") {
            out.kind = PrivateFrame::Kind::Orders;
            for (const element& e : root["data"].get_array())
                if (auto u = order_update(e, universe))
                    out.orders.push_back(std::move(*u));
        } else if (channel == "userFills") {
            out.kind = PrivateFrame::Kind::Fills;
            bool snapshot = false;
            if (root["data"]["isSnapshot"].get(snapshot) == simdjson::SUCCESS)
                out.snapshot = snapshot;
            for (const element& e : root["data"]["fills"].get_array())
                if (auto f = fill_of(e, universe))
                    out.fills.push_back(std::move(*f));
        } else if (channel == "subscriptionResponse") {
            out.kind = PrivateFrame::Kind::Ack;
            out.channel = str(root["data"]["subscription"], "type");
        } else if (channel == "pong") {
            out.kind = PrivateFrame::Kind::Pong;
        } else if (channel == "error") {
            out.kind = PrivateFrame::Kind::Error;
            out.channel = std::string(str(root, "data")).substr(0, 300);
        } else {
            fail("不认识的频道 " + std::string(channel.substr(0, 40)));
        }
        return out;
    });
}

Universe AccountParser::universe(std::string_view body) {
    return json_->run(body, [](const element& root) {
        Universe out;
        std::uint32_t asset = 0;
        for (const element& e : root["universe"].get_array()) {
            const std::int64_t decimals = e["szDecimals"].get_int64();
            if (decimals < 0 || decimals > kPerpPriceDecimals)
                fail("szDecimals 不在 0 到 6 之间");
            bool delisted = false;
            if (e["isDelisted"].get(delisted) != simdjson::SUCCESS)
                delisted = false;
            // 下架的也占一个下标，不能跳过
            if (!out.emplace(str(e, "name"), Coin{asset++, static_cast<int>(decimals), delisted})
                     .second)
                fail("品种重名");
        }
        if (out.empty())
            fail("品种表是空的");
        return out;
    });
}

std::vector<Kline> AccountParser::candles(std::string_view body, const Instrument& instrument,
                                          std::int64_t recv_ts) {
    return json_->run(body, [&](const element& root) {
        std::vector<Kline> out;
        for (const element& e : root.get_array()) {
            out.push_back(kline(e, instrument, recv_ts));
            if (out.size() > 1 && out[out.size() - 2].open_time_ns >= out.back().open_time_ns)
                fail("K 线没有按时间排好");
        }
        return out;
    });
}

std::vector<std::pair<std::int64_t, std::int64_t>> AccountParser::funding(std::string_view body) {
    return json_->run(body, [](const element& root) {
        std::vector<std::pair<std::int64_t, std::int64_t>> out;
        for (const element& e : root.get_array())
            out.emplace_back(millis(e, "time"),
                             rounded(str(e, "fundingRate"), core::kMoneyExp, "资金费率"));
        return out;
    });
}

AccountSnapshot AccountParser::account(std::string_view body, const Universe& universe) {
    return json_->run(body, [&](const element& root) {
        AccountSnapshot a;
        a.time_ms = millis(root, "time");
        a.equity = rounded(str(root["marginSummary"], "accountValue"), core::kMoneyExp, "权益");
        a.maint_margin =
            rounded(str(root, "crossMaintenanceMarginUsed"), core::kMoneyExp, "维持保证金");
        a.wallet = a.equity;
        for (const element& e : root["assetPositions"].get_array()) {
            const element p = e["position"];
            Position out;
            out.coin = str(p, "coin");
            out.unrealized = rounded(str(p, "unrealizedPnl"), core::kMoneyExp, "未实现盈亏");
            if (__builtin_sub_overflow(a.wallet, out.unrealized, &a.wallet))
                fail("金额太大");
            const Coin* c = coin_of(universe, out.coin);
            if (!c) {
                out.problem = out.coin.substr(0, 40) + " 的持仓不在品种表里";
                a.positions.push_back(std::move(out));
                continue;
            }
            if (str(e, "type") != "oneWay")
                out.problem = out.coin + " 的持仓不是单向模式";
            // 逐仓的维持保证金不在上面那个数里，风控会少算
            else if (str(p["leverage"], "type") != "cross")
                out.problem = out.coin + " 的持仓是逐仓，只支持全仓";
            const int price_exp = kPerpPriceDecimals - c->sz_decimals;
            out.qty = fixed(str(p, "szi"), c->sz_decimals, "持仓数量");
            if (out.qty == 0)
                continue;
            out.entry_price = rounded(str(p, "entryPx"), price_exp, "开仓均价");
            std::string_view liq;
            if (!p["liquidationPx"].is_null()) {
                liq = str(p, "liquidationPx");
                out.liq_price = std::max<std::int64_t>(rounded(liq, price_exp, "强平价"), 0);
            }
            a.positions.push_back(std::move(out));
        }
        return a;
    });
}

std::string AccountSnapshot::problem() const {
    for (const auto& p : positions)
        if (!p.problem.empty())
            return p.problem;
    return {};
}

std::optional<OrderUpdate> AccountParser::order_status(std::string_view body,
                                                       const Universe& universe) {
    return json_->run(body, [&](const element& root) -> std::optional<OrderUpdate> {
        const std::string_view status = str(root, "status");
        if (status == "unknownOid")
            return {};
        if (status != "order")
            fail("查单的回答不认识");
        auto u = order_update(root["order"], universe);
        if (!u)
            fail("查到的单不是我们的编号");
        return u;
    });
}

std::vector<std::pair<std::uint32_t, std::uint64_t>>
AccountParser::open_orders(std::string_view body, const Universe& universe, std::string& unknown) {
    return json_->run(body, [&](const element& root) {
        std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
        for (const element& e : root.get_array()) {
            const std::string_view name = str(e, "coin");
            if (const Coin* c = coin_of(universe, name))
                out.emplace_back(c->asset, e["oid"].get_uint64().value());
            // 现货（@107、PURR/USDC）、其他交易区（xyz:NVDA）、事件合约（#10）的名字里都有符号
            else if (std::ranges::all_of(name, [](char ch) {
                         return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
                                (ch >= 'A' && ch <= 'Z');
                     }))
                unknown = name.substr(0, 40);
        }
        return out;
    });
}

std::vector<Fill> AccountParser::fills(std::string_view body, const Universe& universe,
                                       std::size_t& total, std::int64_t& last_ms) {
    return json_->run(body, [&](const element& root) {
        std::vector<Fill> out;
        total = 0;
        last_ms = 0;
        for (const element& e : root.get_array()) {
            ++total;
            last_ms = std::max(last_ms, millis(e, "time"));
            if (auto f = fill_of(e, universe))
                out.push_back(std::move(*f));
        }
        return out;
    });
}

std::pair<std::int64_t, std::int64_t> AccountParser::top_of_book(std::string_view body,
                                                                 int price_exp) {
    return json_->run(body, [&](const element& root) {
        auto best = [&](std::size_t side) -> std::int64_t {
            const auto levels = root["levels"].at(side).get_array().value();
            if (levels.size() == 0)
                return 0;
            return positive(str(levels.at(0), "px"), price_exp, "盘口价格");
        };
        const std::pair<std::int64_t, std::int64_t> out{best(0), best(1)};
        if (out.second != 0 && out.first >= out.second)
            fail("买一不低于卖一");
        return out;
    });
}

Leverage AccountParser::leverage(std::string_view body) {
    return json_->run(body, [](const element& root) {
        const element l = root["leverage"];
        return Leverage{str(l, "type") == "cross", l["value"].get_int64()};
    });
}

Role AccountParser::role(std::string_view body) {
    return json_->run(body, [](const element& root) {
        Role r{std::string(str(root, "role")), {}};
        if (r.role == "agent")
            r.owner = str(root["data"], "user");
        else if (r.role == "subAccount")
            r.owner = str(root["data"], "master");
        return r;
    });
}

std::string AccountParser::text(std::string_view body) {
    return json_->run(body,
                      [](const element& root) { return std::string(root.get_string().value()); });
}

std::int64_t AccountParser::actions_left(std::string_view body) {
    return json_->run(body, [](const element& root) {
        const std::int64_t used = root["nRequestsUsed"].get_int64(),
                           cap = root["nRequestsCap"].get_int64(),
                           reserved = root["nRequestsSurplus"].get_int64();
        std::int64_t left = 0;
        if (used < 0 || cap < 0 || reserved < 0 ||
            __builtin_add_overflow(std::max<std::int64_t>(cap - used, 0), reserved, &left))
            fail("动作额度不合理");
        return left;
    });
}

ExchangeReply AccountParser::exchange(std::string_view body) {
    return json_->run(body, [](const element& root) {
        ExchangeReply out;
        const std::string_view status = str(root, "status");
        if (status == "err") {
            out.error = std::string(str(root, "response")).substr(0, 300);
            return out;
        }
        if (status != "ok")
            fail("交易请求的回答不认识");
        out.ok = true;
        const element response = root["response"];
        if (str(response, "type") == "default") // scheduleCancel
            return out;
        for (const element& e : response["data"]["statuses"].get_array()) {
            using Kind = ExchangeReply::Status::Kind;
            ExchangeReply::Status s;
            std::string_view text;
            element inner;
            if (e.get(text) == simdjson::SUCCESS) {
                if (text != "success")
                    fail("不认识的结果");
                s.kind = Kind::Success;
            } else if (e["resting"].get(inner) == simdjson::SUCCESS) {
                s.kind = Kind::Resting;
                s.oid = inner["oid"].get_uint64();
            } else if (e["filled"].get(inner) == simdjson::SUCCESS) {
                s.kind = Kind::Filled;
                s.oid = inner["oid"].get_uint64();
                s.total_sz = str(inner, "totalSz");
            } else {
                s.kind = Kind::Error;
                s.error = std::string(str(e, "error")).substr(0, 300);
            }
            out.statuses.push_back(std::move(s));
        }
        return out;
    });
}

RejectReason reject_reason(std::string_view error) {
    // 原文见官方文档 Error responses。只认关键的几个词，后面常跟着 asset=… 之类的内容
    constexpr std::pair<std::string_view, RejectReason> kRules[] = {
        {"tick size", RejectReason::BadPrice},
        {"minimum value", RejectReason::BelowMinNotional},
        {"immediately matched", RejectReason::WouldCross},
        {"Insufficient margin", RejectReason::InsufficientFunds},
        {"never placed", RejectReason::UnknownOrder},
        {"invalid size", RejectReason::BadQty},
        {"invalid price", RejectReason::BadPrice},
    };
    for (const auto& [text, reason] : kRules)
        if (error.find(text) != error.npos)
            return reason;
    return RejectReason::None;
}

} // namespace quant::venues::hyperliquid

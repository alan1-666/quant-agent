#include "quant/venues/binance/parser.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <limits>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <simdjson.h>

#include "quant/core/fixed.hpp"

namespace quant::venues::binance {
namespace {

using core::Instrument;
using nlohmann::json;
namespace ondemand = simdjson::ondemand;

constexpr std::int64_t kMinuteNs = 60'000'000'000;

[[noreturn]] void bad(const char* what) {
    throw ParseError(std::string("币安的数据不对：") + what);
}

std::int64_t fixed(std::string_view text, int exp, const char* what) {
    const auto v = core::parse_fixed(text, exp);
    if (!v)
        bad(what);
    return *v;
}
std::int64_t positive(std::string_view text, int exp, const char* what) {
    const std::int64_t v = fixed(text, exp, what);
    if (v <= 0)
        bad(what);
    return v;
}
std::int64_t not_negative(std::string_view text, int exp, const char* what) {
    const std::int64_t v = fixed(text, exp, what);
    if (v < 0)
        bad(what);
    return v;
}

// 小数位比品种的精度多时四舍五入（一半时远离 0）。只给标记价、均价、强平价这类算出来的价格用，
// 它们本来就不在价格网格上；真正的报价和成交价必须能精确表示。
std::int64_t rounded(std::string_view text, int exp, const char* what) {
    const std::size_t dot = text.find('.');
    const auto keep = static_cast<std::size_t>(exp);
    if (dot == std::string_view::npos || text.size() - dot - 1 <= keep)
        return fixed(text, exp, what);
    const std::string_view rest = text.substr(dot + 1 + keep);
    if (!std::all_of(rest.begin(), rest.end(), [](char c) { return c >= '0' && c <= '9'; }))
        bad(what);
    const std::int64_t v = fixed(text.substr(0, exp == 0 ? dot : dot + 1 + keep), exp, what);
    if (rest.front() < '5')
        return v;
    if (v == std::numeric_limits<std::int64_t>::max() ||
        v == std::numeric_limits<std::int64_t>::min())
        bad(what);
    return text.front() == '-' ? v - 1 : v + 1;
}

std::int64_t ms_to_ns(std::int64_t ms, const char* what) {
    if (ms <= 0 || ms > 9'000'000'000'000) // 公元 2255 年，再大就放不进纳秒了
        bad(what);
    return ms * 1'000'000;
}

void check_bar(const core::Kline& k) {
    if (k.open_time_ns % kMinuteNs != 0)
        bad("K 线的开盘时间不在整分钟上");
    if (k.high < std::max(k.open, k.close) || k.low > std::min(k.open, k.close))
        bad("K 线的最高最低价和开收盘价矛盾");
}

} // namespace

Symbols index_symbols(std::span<const Instrument> instruments) {
    Symbols out;
    for (const auto& in : instruments)
        out.emplace(in.symbol, in);
    return out;
}

// ---- 行情帧 ----

struct FrameParser::Impl {
    Symbols symbols;
    ondemand::parser parser;
    std::string buffer; // simdjson 要求内容后面留一段可读的空间，所以拷一份

    const Instrument& instrument(std::string_view symbol) const {
        const auto it = symbols.find(symbol);
        if (it == symbols.end())
            bad("没订阅过的品种");
        return it->second;
    }

    bool parse(std::string_view frame, std::int64_t recv_ts, core::Msg& out) {
        buffer.assign(frame);
        buffer.append(simdjson::SIMDJSON_PADDING, '\0');
        ondemand::document doc = parser.iterate(buffer.data(), frame.size(), buffer.size());
        ondemand::object o = doc.get_object();
        ondemand::object data;
        if (o["data"].get_object().get(data) == simdjson::SUCCESS)
            o = data;
        std::string_view type;
        if (o["e"].get_string().get(type) != simdjson::SUCCESS) {
            // 订阅的应答是 {"result":null,"id":1}
            if (o["result"].is_null())
                return false;
            bad("认不出的行情帧");
        }
        if (type == "bookTicker")
            return book_ticker(o, recv_ts, out);
        if (type == "kline")
            return kline(o, recv_ts, out);
        if (type == "markPriceUpdate")
            return mark_price(o, recv_ts, out);
        bad("没订阅过的行情类型");
    }

    // 先取完外层再进里层：simdjson 的 On-Demand 只能往前走，回头取要重扫。
    bool book_ticker(ondemand::object& o, std::int64_t recv_ts, core::Msg& out) {
        const Instrument& in = instrument(o["s"].get_string());
        core::Bbo b{.recv_ts = recv_ts, .instrument_id = in.id};
        b.bid = positive(o["b"].get_string(), in.price_exp, "买一价");
        b.bid_qty = not_negative(o["B"].get_string(), in.qty_exp, "买一量");
        b.ask = positive(o["a"].get_string(), in.price_exp, "卖一价");
        b.ask_qty = not_negative(o["A"].get_string(), in.qty_exp, "卖一量");
        b.exch_ts = ms_to_ns(o["E"].get_int64(), "盘口时间");
        if (b.bid >= b.ask)
            bad("买一价不低于卖一价");
        out = b;
        return true;
    }

    bool kline(ondemand::object& o, std::int64_t recv_ts, core::Msg& out) {
        const std::int64_t exch_ts = ms_to_ns(o["E"].get_int64(), "K 线时间");
        const Instrument& in = instrument(o["s"].get_string());
        ondemand::object k = o["k"].get_object();
        core::Kline bar{.exch_ts = exch_ts, .recv_ts = recv_ts, .instrument_id = in.id};
        bar.open_time_ns = ms_to_ns(k["t"].get_int64(), "K 线的开盘时间");
        if (std::string_view(k["i"].get_string()) != "1m")
            bad("K 线周期不是 1 分钟");
        bar.open = positive(k["o"].get_string(), in.price_exp, "开盘价");
        bar.close = positive(k["c"].get_string(), in.price_exp, "收盘价");
        bar.high = positive(k["h"].get_string(), in.price_exp, "最高价");
        bar.low = positive(k["l"].get_string(), in.price_exp, "最低价");
        bar.volume = not_negative(k["v"].get_string(), in.qty_exp, "成交量");
        const bool closed = k["x"].get_bool();
        check_bar(bar);
        if (!closed)
            return false;
        out = bar;
        return true;
    }

    bool mark_price(ondemand::object& o, std::int64_t recv_ts, core::Msg& out) {
        core::Funding f{.recv_ts = recv_ts};
        f.exch_ts = ms_to_ns(o["E"].get_int64(), "标记价时间");
        const Instrument& in = instrument(o["s"].get_string());
        f.instrument_id = in.id;
        f.mark = rounded(o["p"].get_string(), in.price_exp, "标记价");
        f.index = rounded(o["i"].get_string(), in.price_exp, "指数价");
        f.rate = rounded(o["r"].get_string(), core::kMoneyExp, "资金费率");
        f.next_ns = ms_to_ns(o["T"].get_int64(), "下次结算时间");
        if (f.mark <= 0 || f.index <= 0)
            bad("标记价或指数价不是正数");
        out = f;
        return true;
    }
};

FrameParser::FrameParser(std::span<const Instrument> instruments)
    : impl_(std::make_unique<Impl>()) {
    impl_->symbols = index_symbols(instruments);
}
FrameParser::~FrameParser() = default;
FrameParser::FrameParser(FrameParser&&) noexcept = default;

bool FrameParser::parse(std::string_view frame, std::int64_t recv_ts, core::Msg& out) {
    try {
        return impl_->parse(frame, recv_ts, out);
    } catch (const simdjson::simdjson_error& e) {
        bad(simdjson::error_message(e.error()));
    }
}

// ---- REST 和用户数据流 ----
// 频率低，用 nlohmann/json，好写好查。

namespace {

template <class F> auto decode(const char* what, std::string_view body, F f) {
    try {
        return f(json::parse(body));
    } catch (const json::exception& e) {
        // e.what() 里有一段原文，不能带出去
        throw ParseError(std::string("币安的数据不对：") + what + "（json 错误 " +
                         std::to_string(e.id) + "）");
    }
}

const std::string& str(const json& j, const char* key) {
    return j.at(key).get_ref<const std::string&>();
}
std::int64_t integer(const json& j, const char* what) {
    // 直接 get 的话，小数会被截断、超大的无符号数会变成负数
    if (!j.is_number_integer() ||
        (j.is_number_unsigned() &&
         j.get<std::uint64_t>() >
             static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
        bad(what);
    return j.get<std::int64_t>();
}
std::int64_t time_ns(const json& j, const char* what) {
    return ms_to_ns(integer(j, what), what);
}

core::Side side_of(const std::string& s) {
    if (s == "BUY")
        return core::Side::Buy;
    if (s == "SELL")
        return core::Side::Sell;
    bad("买卖方向");
}
OrderInfo::State state_of(const std::string& s) {
    using enum OrderInfo::State;
    if (s == "NEW" || s == "PARTIALLY_FILLED")
        return Open;
    if (s == "FILLED")
        return Filled;
    if (s == "CANCELED" || s == "EXPIRED" || s == "EXPIRED_IN_MATCH")
        return Canceled;
    if (s == "REJECTED")
        return Rejected;
    bad("订单状态");
}

// 两处的字段名不同，内容一样：REST 是全名，用户数据流是单个字母。
struct OrderKeys {
    const char *symbol, *cl_id, *order_id, *side, *state, *price, *qty, *executed, *time;
};
constexpr OrderKeys kRestOrder{"symbol", "clientOrderId", "orderId",     "side",      "status",
                               "price",  "origQty",       "executedQty", "updateTime"};
constexpr OrderKeys kStreamOrder{"s", "c", "i", "S", "X", "p", "q", "z", "T"};

OrderInfo order_from(const json& j, const OrderKeys& k, const Symbols& symbols) {
    OrderInfo o;
    o.symbol = str(j, k.symbol);
    o.cl_id = parse_client_order_id(str(j, k.cl_id));
    o.order_id = integer(j.at(k.order_id), "订单编号");
    o.side = side_of(str(j, k.side));
    o.state = state_of(str(j, k.state));
    o.ts_ns = time_ns(j.at(k.time), "订单时间");
    if (const auto it = symbols.find(o.symbol); it != symbols.end()) {
        const Instrument& in = it->second;
        o.instrument_id = in.id;
        o.price = not_negative(str(j, k.price), in.price_exp, "订单价格"); // 市价单是 0
        o.qty = not_negative(str(j, k.qty), in.qty_exp, "订单数量");
        o.executed = not_negative(str(j, k.executed), in.qty_exp, "累计成交量");
        if (o.executed > o.qty && o.qty != 0) // 触发后全平的单数量是 0
            bad("累计成交量超过订单数量");
    }
    return o;
}

void set_fee(Trade& t, const std::string& fee, const std::string& asset) {
    t.fee_in_usdt = asset == "USDT";
    if (t.fee_in_usdt)
        t.fee = rounded(fee, core::kMoneyExp, "手续费");
}

} // namespace

std::vector<core::Kline> parse_klines(std::string_view body, const Instrument& in,
                                      std::int64_t recv_ts) {
    return decode("K 线", body, [&](const json& rows) {
        std::vector<core::Kline> out;
        if (!rows.is_array())
            bad("K 线不是数组");
        for (const json& r : rows) {
            const auto text = [&](std::size_t i) -> const std::string& {
                return r.at(i).get_ref<const std::string&>();
            };
            core::Kline k{.recv_ts = recv_ts, .instrument_id = in.id, .backfill = 1};
            k.open_time_ns = time_ns(r.at(0), "K 线的开盘时间");
            k.open = positive(text(1), in.price_exp, "开盘价");
            k.high = positive(text(2), in.price_exp, "最高价");
            k.low = positive(text(3), in.price_exp, "最低价");
            k.close = positive(text(4), in.price_exp, "收盘价");
            k.volume = not_negative(text(5), in.qty_exp, "成交量");
            check_bar(k);
            if (!out.empty() && k.open_time_ns <= out.back().open_time_ns)
                bad("K 线没有按时间排好");
            out.push_back(k);
        }
        return out;
    });
}

std::vector<core::Funding> parse_funding_rates(std::string_view body, const Instrument& in,
                                               std::int64_t recv_ts) {
    return decode("资金费率", body, [&](const json& rows) {
        std::vector<core::Funding> out;
        if (!rows.is_array())
            bad("资金费率不是数组");
        for (const json& r : rows) {
            if (str(r, "symbol") != in.symbol)
                bad("资金费率的品种");
            core::Funding f{.recv_ts = recv_ts, .instrument_id = in.id, .settled = 1};
            f.exch_ts = time_ns(r.at("fundingTime"), "结算时间");
            f.next_ns = (f.exch_ts + kMinuteNs / 2) / kMinuteNs * kMinuteNs;
            f.rate = rounded(str(r, "fundingRate"), core::kMoneyExp, "资金费率");
            f.mark = rounded(str(r, "markPrice"), in.price_exp, "结算标记价");
            if (f.mark <= 0)
                bad("结算标记价");
            if (!out.empty() && f.next_ns < out.back().next_ns)
                bad("资金费率没有按时间排好");
            if (!out.empty() && f.next_ns == out.back().next_ns) {
                if (__builtin_add_overflow(out.back().rate, f.rate, &out.back().rate))
                    bad("资金费率");
            } else {
                out.push_back(f);
            }
        }
        if (rows.size() >= kFundingPage && out.size() > 1)
            out.pop_back();
        return out;
    });
}

std::int64_t parse_server_time_ms(std::string_view body) {
    return decode("服务器时间", body, [](const json& j) {
        return time_ns(j.at("serverTime"), "服务器时间") / 1'000'000;
    });
}

OrderInfo parse_order(std::string_view body, const Symbols& symbols) {
    return decode("订单", body, [&](const json& j) { return order_from(j, kRestOrder, symbols); });
}

std::vector<OrderInfo> parse_orders(std::string_view body, const Symbols& symbols) {
    return decode("挂单列表", body, [&](const json& rows) {
        std::vector<OrderInfo> out;
        if (!rows.is_array())
            bad("挂单列表不是数组");
        for (const json& j : rows)
            out.push_back(order_from(j, kRestOrder, symbols));
        return out;
    });
}

std::vector<Trade> parse_trades(std::string_view body, const Instrument& in) {
    return decode("成交列表", body, [&](const json& rows) {
        std::vector<Trade> out;
        if (!rows.is_array())
            bad("成交列表不是数组");
        for (const json& j : rows) {
            if (str(j, "symbol") != in.symbol)
                bad("成交的品种");
            Trade t{.id = integer(j.at("id"), "成交编号"),
                    .order_id = integer(j.at("orderId"), "订单编号"),
                    .side = side_of(str(j, "side")),
                    .price = positive(str(j, "price"), in.price_exp, "成交价"),
                    .qty = positive(str(j, "qty"), in.qty_exp, "成交量"),
                    .is_maker = j.at("maker").get<bool>(),
                    .ts_ns = time_ns(j.at("time"), "成交时间")};
            set_fee(t, str(j, "commission"), str(j, "commissionAsset"));
            out.push_back(t);
        }
        return out;
    });
}

std::vector<Position> parse_positions(std::string_view body, const Symbols& symbols) {
    return decode("持仓", body, [&](const json& rows) {
        std::vector<Position> out;
        if (!rows.is_array())
            bad("持仓不是数组");
        for (const json& j : rows) {
            Position p{.symbol = str(j, "symbol")};
            const auto it = symbols.find(p.symbol);
            const bool known = it != symbols.end();
            const int price_exp = known ? it->second.price_exp : 8;
            p.instrument_id = known ? it->second.id : 0;
            p.position = fixed(str(j, "positionAmt"), known ? it->second.qty_exp : 8, "持仓量");
            if (p.position == 0)
                continue; // 只有挂单、没有持仓的品种也会列出来
            if (str(j, "positionSide") != "BOTH")
                bad("账户是双向持仓");
            p.entry_price = rounded(str(j, "entryPrice"), price_exp, "开仓均价");
            p.liq_price =
                std::max<std::int64_t>(rounded(str(j, "liquidationPrice"), price_exp, "强平价"), 0);
            p.mark = rounded(str(j, "markPrice"), price_exp, "标记价");
            p.notional = rounded(str(j, "notional"), core::kMoneyExp, "持仓名义");
            out.push_back(std::move(p));
        }
        return out;
    });
}

AccountInfo parse_account(std::string_view body) {
    return decode("账户", body, [](const json& j) {
        const auto money = [&](const char* key) {
            return rounded(str(j, key), core::kMoneyExp, "账户金额");
        };
        return AccountInfo{.wallet = money("totalWalletBalance"),
                           .equity = money("totalMarginBalance"),
                           .maint_margin = money("totalMaintMargin")};
    });
}

std::string parse_listen_key(std::string_view body) {
    return decode("listenKey", body, [](const json& j) {
        const std::string key = str(j, "listenKey");
        // 要拼进网址，只认字母和数字
        const auto ok = [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        };
        if (key.empty() || !std::all_of(key.begin(), key.end(), ok))
            bad("listenKey");
        return key;
    });
}

UserEvent parse_user_event(std::string_view frame, const Symbols& symbols) {
    return decode("用户数据流", frame, [&](const json& root) {
        const json& j = root.contains("data") ? root.at("data") : root;
        const std::string& type = str(j, "e");
        UserEvent ev;
        if (type == "listenKeyExpired") {
            ev.kind = UserEvent::Kind::ListenKeyExpired;
        } else if (type == "ACCOUNT_CONFIG_UPDATE") {
            ev.kind = UserEvent::Kind::SettingsChanged;
        } else if (type == "ACCOUNT_UPDATE") {
            // 余额和持仓的变化不往外发：它不是快照，core 按快照对账。
            // 只看一种原因：逐仓、全仓被人改了
            if (str(j.at("a"), "m") == "MARGIN_TYPE_CHANGE")
                ev.kind = UserEvent::Kind::SettingsChanged;
        } else if (type == "ORDER_TRADE_UPDATE") {
            const json& o = j.at("o");
            ev.kind = UserEvent::Kind::Order;
            ev.order = order_from(o, kStreamOrder, symbols);
            const std::int64_t id = integer(o.at("t"), "成交编号");
            const auto it = symbols.find(ev.order.symbol);
            // x 不只有 TRADE：强平的成交是 CALCULATED。按有没有成交编号和数量判断
            if (id > 0 && it != symbols.end()) {
                const std::int64_t qty = not_negative(str(o, "l"), it->second.qty_exp, "成交量");
                if (qty > 0) {
                    Trade t{.id = id,
                            .order_id = ev.order.order_id,
                            .side = ev.order.side,
                            .price = positive(str(o, "L"), it->second.price_exp, "成交价"),
                            .qty = qty,
                            .is_maker = o.at("m").get<bool>(),
                            .ts_ns = ev.order.ts_ns};
                    if (o.contains("n")) // 没有手续费时可能不带这两个字段
                        set_fee(t, str(o, "n"), str(o, "N"));
                    ev.trade = t;
                }
            }
        }
        return ev;
    });
}

// ---- 订单号和签名 ----

std::string client_order_id(std::uint64_t cl_id) {
    return "q" + std::to_string(cl_id);
}

std::uint64_t parse_client_order_id(std::string_view text) {
    std::uint64_t v = 0;
    if (text.size() < 2 || text.front() != 'q')
        return 0;
    const auto [ptr, ec] = std::from_chars(text.data() + 1, text.data() + text.size(), v);
    // 转回去再比一遍，"q007" 这种别人写的就认不成我们的 7
    return ec == std::errc{} && ptr == text.data() + text.size() && client_order_id(v) == text ? v
                                                                                               : 0;
}

std::string sign(std::string_view secret, std::string_view payload) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> mac;
    unsigned int n = 0;
    if (HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
             reinterpret_cast<const unsigned char*>(payload.data()), payload.size(), mac.data(),
             &n) == nullptr)
        throw std::runtime_error("HMAC 计算失败");
    std::string out;
    out.reserve(n * 2);
    for (unsigned int i = 0; i < n; ++i) {
        constexpr char hex[] = "0123456789abcdef";
        out += hex[mac[i] >> 4];
        out += hex[mac[i] & 15];
    }
    return out;
}

} // namespace quant::venues::binance

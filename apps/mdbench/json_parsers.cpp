#include "json_parsers.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "quant/core/fixed.hpp"

namespace quant::mdbench {

using core::Instrument;
using nlohmann::json;

namespace {

constexpr std::int64_t kMsNs = 1'000'000;
constexpr std::int64_t kMinuteMs = 60'000, kHourNs = 3'600'000'000'000;

// 两家的错误类型不同，取字段的办法一样。
template <class Error> struct Fields {
    [[noreturn]] static void bad(const std::string& what) {
        throw Error("数据不对（nlohmann）：" + what);
    }
    static const std::string& text(const json& j, const char* key) {
        return j.at(key).get_ref<const std::string&>();
    }
    static std::int64_t integer(const json& j, const char* key) {
        const json& v = j.at(key);
        // 直接 get 的话，小数会被截断、超大的无符号数会变成负数
        if (!v.is_number_integer() ||
            (v.is_number_unsigned() &&
             v.get<std::uint64_t>() >
                 static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
            bad(key);
        return v.get<std::int64_t>();
    }
    static std::int64_t fixed(const json& j, const char* key, int exp, std::int64_t least) {
        const auto v = core::parse_fixed(text(j, key), exp);
        if (!v || *v < least)
            bad(key);
        return *v;
    }
    static std::int64_t positive(const json& j, const char* key, int exp) {
        return fixed(j, key, exp, 1);
    }
    static std::int64_t not_negative(const json& j, const char* key, int exp) {
        return fixed(j, key, exp, 0);
    }
    // 小数位多出来的四舍五入，一半时远离 0。
    static std::int64_t rounded(const json& j, const char* key, int exp) {
        const std::string_view s = text(j, key);
        const std::size_t dot = s.find('.');
        const std::size_t keep = dot == s.npos ? s.npos : dot + 1 + static_cast<std::size_t>(exp);
        if (keep >= s.size())
            return fixed(j, key, exp, std::numeric_limits<std::int64_t>::min());
        const std::string_view rest = s.substr(keep);
        const auto v = core::parse_fixed(s.substr(0, exp == 0 ? dot : keep), exp);
        std::int64_t out = v.value_or(0);
        if (!v || !std::ranges::all_of(rest, [](char c) { return c >= '0' && c <= '9'; }) ||
            (rest.front() >= '5' && __builtin_add_overflow(out, s.front() == '-' ? -1 : 1, &out)))
            bad(key);
        return out;
    }
};

template <class Error, class F> auto decode(std::string_view frame, F f) {
    try {
        return f(json::parse(frame));
    } catch (const json::exception& e) { // 原文不带出去
        Fields<Error>::bad("json 错误 " + std::to_string(e.id));
    }
}

template <class Error> void check_bar(const core::Kline& k) {
    if (k.high < std::max(k.open, k.close) || k.low > std::min(k.open, k.close))
        Fields<Error>::bad("K 线的高低价和开收盘价矛盾");
}

} // namespace

// ---- 币安 ----

NlohmannBinance::NlohmannBinance(std::span<const Instrument> instruments)
    : symbols_(venues::binance::index_symbols(instruments)) {}

bool NlohmannBinance::parse(std::string_view frame, std::int64_t recv_ts, core::Msg& out) const {
    using Error = venues::binance::ParseError;
    using F = Fields<Error>;
    return decode<Error>(frame, [&](const json& root) {
        const auto data = root.find("data");
        const json& o = data != root.end() ? *data : root;
        const auto type = o.find("e");
        if (type == o.end()) {
            if (o.at("result").is_null()) // 订阅的应答
                return false;
            F::bad("认不出的行情帧");
        }
        const auto time_ns = [](const json& j, const char* key) {
            const std::int64_t ms = F::integer(j, key);
            if (ms <= 0 || ms > 9'000'000'000'000)
                F::bad(key);
            return ms * kMsNs;
        };
        const auto it = symbols_.find(F::text(o, "s"));
        if (it == symbols_.end())
            F::bad("没订阅过的品种");
        const Instrument& in = it->second;
        if (*type == "bookTicker") {
            core::Bbo b{.recv_ts = recv_ts, .instrument_id = in.id};
            b.bid = F::positive(o, "b", in.price_exp);
            b.bid_qty = F::not_negative(o, "B", in.qty_exp);
            b.ask = F::positive(o, "a", in.price_exp);
            b.ask_qty = F::not_negative(o, "A", in.qty_exp);
            b.exch_ts = time_ns(o, "E");
            if (b.bid >= b.ask)
                F::bad("买一价不低于卖一价");
            out = b;
            return true;
        }
        if (*type == "kline") {
            const json& k = o.at("k");
            core::Kline bar{.exch_ts = time_ns(o, "E"), .recv_ts = recv_ts, .instrument_id = in.id};
            bar.open_time_ns = time_ns(k, "t");
            if (F::text(k, "i") != "1m" || bar.open_time_ns % (kMinuteMs * kMsNs) != 0)
                F::bad("K 线的周期或开盘时间");
            bar.open = F::positive(k, "o", in.price_exp);
            bar.close = F::positive(k, "c", in.price_exp);
            bar.high = F::positive(k, "h", in.price_exp);
            bar.low = F::positive(k, "l", in.price_exp);
            bar.volume = F::not_negative(k, "v", in.qty_exp);
            check_bar<Error>(bar);
            if (!k.at("x").get<bool>())
                return false;
            out = bar;
            return true;
        }
        if (*type == "markPriceUpdate") {
            core::Funding f{.exch_ts = time_ns(o, "E"), .recv_ts = recv_ts, .instrument_id = in.id};
            f.mark = F::rounded(o, "p", in.price_exp);
            f.index = F::rounded(o, "i", in.price_exp);
            f.rate = F::rounded(o, "r", core::kMoneyExp);
            f.next_ns = time_ns(o, "T");
            if (f.mark <= 0 || f.index <= 0)
                F::bad("标记价或指数价不是正数");
            out = f;
            return true;
        }
        F::bad("没订阅过的行情类型");
    });
}

// ---- Hyperliquid ----

NlohmannHyperliquid::NlohmannHyperliquid(std::vector<Instrument> instruments)
    : instruments_(std::move(instruments)) {}

venues::hyperliquid::MarketFrame NlohmannHyperliquid::parse(std::int64_t recv_ts,
                                                            std::string_view frame) const {
    using venues::hyperliquid::MarketFrame;
    using Kind = MarketFrame::Kind;
    using Error = venues::hyperliquid::ParseError;
    using F = Fields<Error>;
    const auto millis = [](const json& j, const char* key) {
        const std::int64_t ms = F::integer(j, key);
        if (ms <= 0 || ms > 4'102'444'800'000)
            F::bad(key);
        return ms;
    };
    const auto find = [&](const std::string& coin) -> const Instrument& {
        const auto it = std::ranges::find(instruments_, coin, &Instrument::symbol);
        if (it == instruments_.end())
            F::bad("收到没有订阅的品种");
        return *it;
    };
    return decode<Error>(frame, [&](const json& root) {
        MarketFrame out;
        const std::string& channel = F::text(root, "channel");
        if (channel == "bbo") {
            const json& d = root.at("data");
            const Instrument& in = find(F::text(d, "coin"));
            out.exch_ms = millis(d, "time");
            const json &bid = d.at("bbo").at(0), &ask = d.at("bbo").at(1);
            out.kind = Kind::Empty;
            if (bid.is_null() || ask.is_null())
                return out;
            core::Bbo b{.exch_ts = out.exch_ms * kMsNs, .recv_ts = recv_ts, .instrument_id = in.id};
            b.bid = F::positive(bid, "px", in.price_exp);
            b.bid_qty = F::positive(bid, "sz", in.qty_exp);
            b.ask = F::positive(ask, "px", in.price_exp);
            b.ask_qty = F::positive(ask, "sz", in.qty_exp);
            if (b.bid >= b.ask)
                F::bad("买一不低于卖一");
            out.kind = Kind::Bbo;
            out.msg = b;
        } else if (channel == "activeAssetCtx") {
            const json &d = root.at("data"), &ctx = d.at("ctx");
            const Instrument& in = find(F::text(d, "coin"));
            core::Funding f{.recv_ts = recv_ts, .instrument_id = in.id};
            f.mark = F::positive(ctx, "markPx", in.price_exp);
            f.index = F::positive(ctx, "oraclePx", in.price_exp);
            f.rate = F::rounded(ctx, "funding", core::kMoneyExp);
            f.next_ns = (recv_ts / kHourNs + 1) * kHourNs;
            out.kind = Kind::Funding;
            out.msg = f;
        } else if (channel == "candle") {
            const json& d = root.at("data");
            const Instrument& in = find(F::text(d, "s"));
            const std::int64_t open_ms = millis(d, "t");
            if (F::text(d, "i") != "1m" || open_ms % kMinuteMs != 0 ||
                millis(d, "T") != open_ms + kMinuteMs - 1)
                F::bad("K 线的周期或开盘时间");
            core::Kline k{
                .recv_ts = recv_ts, .open_time_ns = open_ms * kMsNs, .instrument_id = in.id};
            k.open = F::positive(d, "o", in.price_exp);
            k.high = F::positive(d, "h", in.price_exp);
            k.low = F::positive(d, "l", in.price_exp);
            k.close = F::positive(d, "c", in.price_exp);
            k.volume = F::rounded(d, "v", in.qty_exp);
            check_bar<Error>(k);
            if (k.volume < 0)
                F::bad("成交量是负数");
            out.kind = Kind::Candle;
            out.exch_ms = open_ms;
            out.msg = k;
        } else if (channel == "subscriptionResponse") {
            const json& sub = root.at("data").at("subscription");
            out.kind = Kind::Ack;
            out.channel = F::text(sub, "type") + "/" + F::text(sub, "coin");
        } else if (channel == "pong") {
            out.kind = Kind::Pong;
        } else if (channel == "error") {
            out.kind = Kind::Error;
            out.error = F::text(root, "data").substr(0, 300);
        } else {
            F::bad("不认识的频道");
        }
        return out;
    });
}

} // namespace quant::mdbench

#include "market.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "quant/core/clock.hpp"

namespace quant::venues::hyperliquid {

using core::Kline;
using core::mono_now_ns;
using core::utc_now_ns;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kMsNs = 1'000'000;
constexpr std::int64_t kMinuteMs = 60'000;
constexpr std::int64_t kHourMs = 3'600'000;
constexpr std::int64_t kSettleMs = 1'000;      // 过了收盘这么久才去拉
constexpr std::int64_t kFlatMs = 3'000;        // 过了收盘这么久还没有，就是这一分钟没有成交
constexpr std::int64_t kFlatBlindMs = 10'000;  // 那一分钟推送没有全程连着，多等一会儿
constexpr std::int64_t kLateNs = 60 * kSecond; // 收盘后超过这么久才拿到的算补的

std::vector<std::uint32_t> ids(const Config& config) {
    std::vector<std::uint32_t> out;
    for (const auto& i : config.market.instruments)
        out.push_back(i.id);
    return out;
}

} // namespace

Market::Market(Context& ctx)
    : ctx_(ctx), client_(ctx.io, ctx.tls, ctx.config.client, ctx.throttle),
      parser_(ctx.config.market.instruments),
      staleness_(core::Venue::Hyperliquid, ids(ctx.config), utc_now_ns()) {
    const std::int64_t now_ms = utc_now_ns() / kMsNs;
    for (const auto& in : ctx.config.market.instruments)
        instruments_.push_back({.info = in,
                                .bars = md::BarSequence(in.id, ctx.config.market.bars_from_ns),
                                .next_funding_ms = (now_ms / kHourMs + 1) * kHourMs});
}

void Market::stop() {
    client_.stop();
    ws_.reset();
}

Market::Instrument& Market::at(std::uint32_t id) {
    return *std::ranges::find(instruments_, id, [](const Instrument& i) { return i.info.id; });
}

void Market::flush() {
    for (const auto& s : std::exchange(status_, {}))
        ctx_.emit(s);
}

void Market::update_venue(bool accounts_ready) {
    accounts_ready_ = accounts_ready;
    // 历史没补完之前也不算可用：策略还没预热，缺的历史补不了时也要让人看见
    const bool warm = std::ranges::none_of(instruments_, &Instrument::first);
    staleness_.set_connected(conn_ms_ > 0 && accounts_ready_ && warm, utc_now_ns(), status_);
    flush();
}

// 先核对品种的精度，再开始收行情。
void Market::load() {
    loading_ = true;
    client_.load_universe([this](Result<Nothing> r) {
        loading_ = false;
        load_at_ = mono_now_ns() + 5 * kSecond;
        if (!r.ok())
            return log("拉品种信息失败：" + r.error);
        for (const auto& i : instruments_) {
            auto it = client_.universe().find(i.info.symbol);
            if (it == client_.universe().end() || it->second.delisted)
                return log(i.info.symbol + " 不在交易所的列表里，或者已经下架");
            if (it->second.sz_decimals != i.info.qty_exp)
                return log(i.info.symbol + " 的数量精度和交易所不一致，refdata 要更新");
        }
        loaded_ = true;
        connect();
    });
}

void Market::connect() {
    ws_ = std::make_unique<net::WsClient>(
        ctx_.io, ctx_.tls, net::WsConfig{.endpoint = ctx_.config.client.api, .target = "/ws"},
        net::WsHandlers{
            .on_open =
                [this](std::uint32_t conn) {
                    if (conn > 1)
                        ctx_.metrics.market_reconnects += 1;
                    conn_ = conn;
                    acks_ = 0;
                    ping_at_ = mono_now_ns() + kPingNs;
                    for (const auto& i : instruments_) {
                        (void)ws_->send(conn, subscribe("bbo", "coin", i.info.symbol));
                        (void)ws_->send(conn, subscribe("activeAssetCtx", "coin", i.info.symbol));
                        (void)ws_->send(conn, subscribe("candle", "coin", i.info.symbol, "1m"));
                    }
                },
            .on_frame = [this](std::uint32_t conn, std::int64_t recv_ts,
                               std::string_view frame) { on_frame(conn, recv_ts, frame); },
            .on_close =
                [this](std::uint32_t conn, const std::string& reason) {
                    log("推送断开：" + reason);
                    if (conn != conn_)
                        return;
                    conn_ = 0;
                    conn_ms_ = 0;
                    update_venue(accounts_ready_);
                }});
}

void Market::on_frame(std::uint32_t conn, std::int64_t recv_ts, std::string_view text) {
    if (ctx_.config.market.raw)
        ctx_.sink->on_raw(recv_ts, conn, {text.data(), text.size()});
    MarketFrame f;
    const std::int64_t begin = mono_now_ns();
    try {
        f = parser_.parse(recv_ts, text);
    } catch (const ParseError& e) {
        // 丢掉这一条。一直出错的话，盘口会因为没有更新而变成陈旧
        ctx_.metrics.parse_errors += 1;
        return log(e.what());
    }
    ctx_.metrics.parse.record(mono_now_ns() - begin);
    ctx_.chain_ms = std::max(ctx_.chain_ms, f.exch_ms);

    using Kind = MarketFrame::Kind;
    switch (f.kind) {
    case Kind::Ack:
        ++acks_;
        break;
    case Kind::Bbo: {
        const auto& b = std::get<core::Bbo>(f.msg);
        staleness_.on_bbo(b.instrument_id, recv_ts, status_);
        ctx_.emit(b);
        flush();
        break;
    }
    case Kind::Funding: {
        const auto& x = std::get<core::Funding>(f.msg);
        Instrument& i = at(x.instrument_id);
        if (recv_ts / kMsNs < i.next_funding_ms)
            i.at_settlement = x;
        i.funding = x;
        ctx_.emit(x);
        break;
    }
    case Kind::Candle: {
        const auto& k = std::get<Kline>(f.msg);
        Instrument& i = at(k.instrument_id);
        i.ws_open_ms = std::max(i.ws_open_ms, k.open_time_ns / kMsNs);
        break;
    }
    case Kind::Error:
        log("订阅出错：" + f.error);
        break;
    case Kind::Pong:
    case Kind::Empty:
        break;
    }
    // 订阅全部确认，而且知道了交易所现在几点，才算连上
    if (conn_ms_ == 0 && acks_ == 3 * instruments_.size() && f.exch_ms > 0) {
        conn_ms_ = f.exch_ms;
        for (auto& i : instruments_)
            i.fetch_at = 0;
        update_venue(accounts_ready_);
    }
}

// ---- K 线 ----

void Market::fetch_bars(Instrument& i) {
    i.fetching = true;
    // 多要前面两根：REST 刚给的线万一后来又变了，这里能发现（内容不同会计数并记日志）
    const std::int64_t next = i.bars.next_open_ns() / kMsNs;
    const std::int64_t from =
        i.first ? next : std::max(next - 2 * kMinuteMs, ctx_.config.market.bars_from_ns / kMsNs);
    client_.candles(i.info, from, ctx_.chain_ms,
                    [this, &i, chain_ms = ctx_.chain_ms](Result<std::vector<Kline>> r) {
                        i.fetching = false;
                        i.fetch_at = mono_now_ns() + kSecond;
                        if (!r.ok())
                            return log(i.info.symbol + " 拉 K 线失败：" + r.error);
                        on_bars(i, chain_ms, r.value);
                        flush();
                    });
}

// chain_ms 是发请求那一刻交易所的时间，回答只会比它新。
void Market::on_bars(Instrument& i, std::int64_t chain_ms, const std::vector<Kline>& got) {
    const std::int64_t next = i.bars.next_open_ns();
    if (!got.empty() && got.front().open_time_ns > next) {
        const std::int64_t missing = (got.front().open_time_ns - next) / md::kMinuteNs;
        i.fetch_at = mono_now_ns() + 60 * kSecond;
        return log(i.info.symbol + " 的历史 K 线缺最前面 " + std::to_string(missing) +
                   " 根（交易所只留最近 5000 根）。补不了，后面的也不会再给");
    }
    for (std::size_t n = 0; n < got.size(); ++n) {
        const std::int64_t end_ms = got[n].open_time_ns / kMsNs + kMinuteMs;
        // 后面已经有更新的线，或者交易所的时间已经过了收盘，这一根才算收完
        if (n + 1 < got.size() || end_ms + kSettleMs <= chain_ms)
            push(i, got[n], chain_ms);
    }
    if (i.last_close == 0) {
        i.fetch_at = mono_now_ns() + 10 * kSecond;
        return log(i.info.symbol + " 从起点到现在一笔成交都没有，没有价格可用");
    }
    // 没有成交的分钟，交易所要等下一笔成交之后才补出平线。等不了，自己按上一根的收盘价补。
    // 已经给了更后面的线、中间却缺一根的不补：那不是没有成交，是数据有问题
    if (i.bars.gap()) {
        i.fetch_at = mono_now_ns() + 10 * kSecond;
        log(i.info.symbol + " 的 K 线中间缺了一段，10 秒后再拉");
    } else {
        for (;;) {
            const std::int64_t open_ms = i.bars.next_open_ns() / kMsNs;
            const bool watched = conn_ms_ > 0 && conn_ms_ <= open_ms;
            if (open_ms + kMinuteMs + (watched ? kFlatMs : kFlatBlindMs) > chain_ms ||
                i.ws_open_ms == open_ms ||
                (!got.empty() && got.back().open_time_ns >= open_ms * kMsNs))
                break;
            Kline flat;
            flat.recv_ts = utc_now_ns();
            flat.open_time_ns = open_ms * kMsNs;
            flat.instrument_id = i.info.id;
            flat.open = flat.high = flat.low = flat.close = i.last_close;
            push(i, flat, chain_ms);
        }
    }
    if (std::exchange(i.first, false))
        update_venue(accounts_ready_);
}

void Market::push(Instrument& i, Kline bar, std::int64_t chain_ms) {
    bar.backfill =
        i.first || (chain_ms - bar.open_time_ns / kMsNs - kMinuteMs) * kMsNs > kLateNs ? 1 : 0;
    std::vector<Kline> out;
    if (i.bars.push(bar, out) == md::BarSequence::Result::Conflict) {
        ctx_.metrics.bar_conflicts += 1;
        log(i.info.symbol + " 开盘 " + std::to_string(bar.open_time_ns / kMsNs) +
            " 的 K 线和已经发出去的不一样");
    }
    for (const auto& k : out) {
        i.last_close = k.close;
        ctx_.emit(k);
        staleness_.on_kline(i.info.id, k.open_time_ns, utc_now_ns(), status_);
    }
}

// ---- 资金费 ----

void Market::fetch_funding(Instrument& i) {
    i.funding_busy = true;
    client_.funding(i.info.symbol, i.next_funding_ms, [this, &i](auto r) {
        i.funding_busy = false;
        i.funding_at = mono_now_ns() + 5 * kSecond;
        if (!r.ok())
            return log(i.info.symbol + " 拉资金费失败：" + r.error);
        for (const auto& [ms, rate] : r.value) {
            if (ms < i.next_funding_ms)
                continue;
            core::Funding f = i.at_settlement.mark > 0 ? i.at_settlement : i.funding;
            f.exch_ts = ms * kMsNs;
            f.recv_ts = utc_now_ns();
            f.settled = 1;
            f.rate = rate;
            f.next_ns = ms / kMinuteMs * kMinuteMs * kMsNs; // 真实的时间是整点后几十毫秒
            ctx_.emit(f);
            i.next_funding_ms = (ms / kHourMs + 1) * kHourMs;
        }
    });
}

void Market::tick(std::int64_t mono) {
    if (mono >= check_at_) {
        check_at_ = mono + kSecond;
        staleness_.check(utc_now_ns(), status_);
        flush();
    }
    if (!loaded_) {
        if (!loading_ && mono >= load_at_)
            load();
        return;
    }
    if (conn_ != 0 && mono >= ping_at_) {
        ping_at_ = mono + kPingNs;
        (void)ws_->send(conn_, kPing);
    }
    if (conn_ms_ == 0)
        return;
    for (auto& i : instruments_) {
        const std::int64_t end_ms = i.bars.next_open_ns() / kMsNs + kMinuteMs;
        if (!i.fetching && mono >= i.fetch_at && ctx_.chain_ms >= end_ms + kSettleMs)
            fetch_bars(i);
        // 没有标记价格就没法记结算，等第一条推送
        if (!i.funding_busy && mono >= i.funding_at && i.funding.mark > 0 &&
            ctx_.chain_ms >= i.next_funding_ms + 2 * kSettleMs)
            fetch_funding(i);
    }
}

} // namespace quant::venues::hyperliquid

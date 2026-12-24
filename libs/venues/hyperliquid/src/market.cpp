#include "market.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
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
constexpr std::int64_t kQuietMs = 3'000;       // 过了收盘这么久还没有新的线，才认为后面真的没有成交
constexpr std::int64_t kQuietBlindMs = 10'000; // 那一分钟推送没有全程连着，多等一会儿
constexpr std::int64_t kLateMs = kMinuteMs;    // 收盘后超过这么久才拿到的算补的
// 每个品种订阅这三个
constexpr std::pair<const char*, const char*> kChannels[] = {
    {"bbo", nullptr}, {"activeAssetCtx", nullptr}, {"candle", "1m"}};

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
      live_funding_ms_((utc_now_ns() / kMsNs / kHourMs + 1) * kHourMs),
      started_mono_(mono_now_ns()),
      staleness_(core::Venue::Hyperliquid, ids(ctx.config), utc_now_ns()) {
    // 每小时整点结算。第一根线那时有效的费率，是起点之前最近那个整点结的，从它补起
    const std::int64_t from_ms = ctx.config.market.bars_from_ns / kMsNs;
    for (const auto& in : ctx.config.market.instruments)
        instruments_.push_back({.info = in,
                                .bars = md::BarSequence(in.id, ctx.config.market.bars_from_ns),
                                .next_funding_ms = from_ms / kHourMs * kHourMs});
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
                    ping_at_ = mono_now_ns() + kPingNs;
                    for (const auto& i : instruments_)
                        for (const auto& [type, interval] : kChannels)
                            pending_.insert(std::string(type) + "/" + i.info.symbol);
                    subscribe_pending();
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

void Market::subscribe_pending() {
    subscribe_at_ = mono_now_ns() + kResubscribeNs;
    for (const auto& i : instruments_)
        for (const auto& [type, interval] : kChannels)
            if (pending_.contains(std::string(type) + "/" + i.info.symbol))
                (void)ws_->send(conn_, subscribe(type, "coin", i.info.symbol, interval));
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
    // 本机的钟慢、又正好在整点前后启动时，启动前就结算过的会被当成刚结算的，再记一笔。
    // 取晚的那个：推送里的时间可能是很久以前最后一次变动的，不能反过来把起点拨早
    if (f.exch_ms > 0 && started_mono_ != 0) {
        const std::int64_t start_ms =
            f.exch_ms - (mono_now_ns() - std::exchange(started_mono_, 0)) / kMsNs;
        live_funding_ms_ = std::max(live_funding_ms_, (start_ms / kHourMs + 1) * kHourMs);
    }

    using Kind = MarketFrame::Kind;
    switch (f.kind) {
    case Kind::Ack:
        pending_.erase(f.channel);
        break;
    case Kind::Bbo: {
        const auto& b = std::get<core::Bbo>(f.msg);
        staleness_.on_bbo(b.instrument_id, recv_ts, status_);
        ctx_.emit(b);
        flush();
        break;
    }
    case Kind::Funding: {
        // 这个推送不带时间，解析时只能按本机的钟写下一次结算。交易所的钟走在前面时以它为准，
        // 时间也要带上：下游靠它分清「下一次」变了是到点了，还是交易所改了时间
        auto x = std::get<core::Funding>(f.msg);
        const std::int64_t now_ms = std::max(recv_ts / kMsNs, ctx_.chain_ms);
        x.exch_ts = ctx_.chain_ms * kMsNs;
        x.next_ns = (now_ms / kHourMs + 1) * kHourMs * kMsNs;
        Instrument& i = at(x.instrument_id);
        if (now_ms < std::max(i.next_funding_ms, live_funding_ms_))
            i.at_settlement = x;
        i.funding = x;
        ctx_.emit(x);
        break;
    }
    case Kind::Candle: {
        const auto& k = std::get<Kline>(f.msg);
        Instrument& i = at(k.instrument_id);
        if (k.open_time_ns >= i.bars.next_open_ns()) {
            std::int64_t& volume = i.seen[k.open_time_ns / kMsNs];
            volume = std::max(volume, k.volume);
        }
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
    if (conn_ms_ == 0 && pending_.empty() && f.exch_ms > 0) {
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

// 后面没有新的线时，这一分钟过了收盘多久，才能认定它收完了，或者没有成交。
std::int64_t Market::quiet_ms(std::int64_t open_ms) const {
    return conn_ms_ > 0 && conn_ms_ <= open_ms ? kQuietMs : kQuietBlindMs;
}

// chain_ms 是发请求那一刻交易所的时间。
void Market::on_bars(Instrument& i, std::int64_t chain_ms, const std::vector<Kline>& got) {
    const std::int64_t next = i.bars.next_open_ns();
    if (!got.empty() && got.front().open_time_ns > next) {
        const std::int64_t missing = (got.front().open_time_ns - next) / md::kMinuteNs;
        i.fetch_at = mono_now_ns() + 60 * kSecond;
        return log(i.info.symbol + " 的历史 K 线缺最前面 " + std::to_string(missing) +
                   " 根（交易所只留最近 5000 根）。补不了，后面的也不会再给");
    }
    for (std::size_t n = 0; n < got.size(); ++n) {
        const std::int64_t open_ms = got[n].open_time_ns / kMsNs, end_ms = open_ms + kMinuteMs;
        const bool last = n + 1 == got.size();
        if (last && chain_ms < end_ms + kSettleMs)
            break; // 还在走的这一分钟
        const auto seen = i.seen.find(open_ms);
        if ((last && i.seen_from(end_ms)) ||
            (seen != i.seen.end() && got[n].volume < seen->second)) {
            log(i.info.symbol + " 开盘 " + std::to_string(open_ms) +
                " 的 K 线，REST 比推送旧，1 秒后再拉");
            break;
        }
        if (last && chain_ms < end_ms + quiet_ms(open_ms))
            break;
        push(i, got[n], chain_ms);
    }
    if (i.last_close == 0) { // 第一根都还没放出来
        if (got.empty()) {
            i.fetch_at = mono_now_ns() + 10 * kSecond;
            log(i.info.symbol + " 从起点到现在一笔成交都没有，没有价格可用");
        }
        return;
    }
    // 没有成交的分钟，交易所要等下一笔成交之后才补出平线。等不了，自己按上一根的收盘价补。
    // 推送或者 REST 里已经有这一分钟或者更后面的，就不补：交易所会给，只是这个节点慢了，
    // 或者数据有问题。补错了改不回来
    if (i.bars.gap()) {
        i.fetch_at = mono_now_ns() + 10 * kSecond;
        log(i.info.symbol + " 的 K 线中间缺了一段，10 秒后再拉");
    } else {
        for (;;) {
            const std::int64_t open_ms = i.bars.next_open_ns() / kMsNs;
            if (open_ms + kMinuteMs + quiet_ms(open_ms) > chain_ms || i.seen_from(open_ms) ||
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
    // 启动时补的历史、断线期间收盘的（连上之前就收盘了）、隔了很久才拿到的，都算补的
    const std::int64_t end_ms = bar.open_time_ns / kMsNs + kMinuteMs;
    bar.backfill = i.first || end_ms <= conn_ms_ || chain_ms - end_ms > kLateMs ? 1 : 0;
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
    i.seen.erase(i.seen.begin(), i.seen.lower_bound(i.bars.next_open_ns() / kMsNs));
}

// ---- 资金费 ----

void Market::fetch_funding(Instrument& i) {
    i.funding_busy = true;
    client_.funding(i.info.symbol, i.next_funding_ms, [this, &i, asked = ctx_.chain_ms](auto r) {
        i.funding_busy = false;
        i.funding_at = mono_now_ns() + 5 * kSecond;
        if (!r.ok())
            return log(i.info.symbol + " 拉资金费失败：" + r.error);
        for (const auto& [ms, rate] : r.value) {
            if (ms < i.next_funding_ms)
                continue;
            const bool live = ms >= live_funding_ms_;
            if (live && i.funding.mark == 0) // 没有价格，账户会记成 0 元，而且不会再记
                return log(i.info.symbol + " 刚结算的资金费率先不给，等标记价格推来。K 线也等它");
            core::Funding f{.instrument_id = i.info.id};
            if (live)
                f = i.at_settlement.mark > 0 ? i.at_settlement : i.funding;
            f.exch_ts = ms * kMsNs;
            f.recv_ts = utc_now_ns();
            f.settled = live ? 1 : 2;
            f.rate = rate;
            f.next_ns = ms / kMinuteMs * kMinuteMs * kMsNs; // 真实的时间是整点后几十毫秒
            ctx_.emit(f);
            i.next_funding_ms = (ms / kHourMs + 1) * kHourMs;
            i.funding_at = 0; // 有进展，后面还有欠的就马上接着要
        }
        if (!i.first || i.funding_done || i.funding_at == 0)
            return;
        // 结算过一会儿才查得到，所以刚过整点时「没有」不算数。过了一分钟还没有，就是这次真的没有：
        // 不能让 K 线等到下一个整点，那期间整个场所都不能用
        i.funding_done = asked % kHourMs >= kMinuteMs;
        log(i.info.symbol + (i.funding_done
                                 ? " 最近的资金费交易所没有给，K 线不等了，先用上一次的费率"
                                 : " 的历史资金费率还没给全，5 秒后再拉。K 线等它补完再开始"));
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
    if (conn_ != 0 && !pending_.empty() && mono >= subscribe_at_)
        subscribe_pending();
    if (conn_ms_ == 0)
        return;
    for (auto& i : instruments_) {
        // 推送里还没有下一分钟的线时，早去了也认定不了收没收完
        const std::int64_t open_ms = i.bars.next_open_ns() / kMsNs, end_ms = open_ms + kMinuteMs;
        // 启动时先等费率补完：线先到的话，策略预热时会把「还没有费率」当成 0 记下来。
        // 平时过了整点 2 秒才去问，太早多半还查不到；启动时 K 线在等，到了整点就问。
        const bool owed = ctx_.chain_ms >= i.next_funding_ms + (i.first ? 0 : 2 * kSettleMs);
        if (!i.fetching && mono >= i.fetch_at && !(i.first && owed && !i.funding_done) &&
            ctx_.chain_ms >= end_ms + (i.seen_from(end_ms) ? kSettleMs : quiet_ms(open_ms)))
            fetch_bars(i);
        if (owed && !i.funding_busy && mono >= i.funding_at &&
            (i.next_funding_ms < live_funding_ms_ || i.funding.mark > 0))
            fetch_funding(i);
    }
}

} // namespace quant::venues::hyperliquid

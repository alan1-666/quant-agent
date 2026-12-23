#include "quant/venues/uniswap_v3/feed.hpp"

#include <algorithm>
#include <deque>
#include <optional>
#include <set>
#include <utility>

#include "eth.hpp"
#include "quant/evm/abi.hpp"
#include "quant/md/bar_sequence.hpp"
#include "quant/md/staleness.hpp"

namespace quant::venues::uniswap_v3 {

using core::Kline;
using md::kMinuteNs;

namespace {

constexpr std::int64_t kNs = 1'000'000'000;

// 请求和响应里的编号，说明每一条是什么。录下来的响应靠它回放，改了旧录像就读不对。
enum Id : std::uint64_t {
    kHead = 1,      // 最新的块
    kHeadSlot0 = 2, // 最新的价格
    kTo = 3,        // 这次处理到哪个块
    kLogs = 4,      // 上次处理到的块之后、到 kTo 为止的事件
    kSlot0 = 5,     // kTo 那个块上合约自己的状态，核对用
    kLiquidity = 6, //
    kFrom = 7,      // 上次处理到的块。哈希变了就是回滚
    kLocate = 8,    // 找起点时试的块
    kHeaders = 100, // 从这里往后都是单个区块头：取 gas 价和事件的时间
};

constexpr std::size_t kMaxHeaders = 50;    // 一批最多问几个区块头。公开节点一批 100 个会回 429
constexpr std::uint64_t kStateDepth = 100; // 不存历史状态的节点只留最近一小段，再旧的不核对
// 确认数要明显小于 kStateDepth：不然和合约状态的核对永远不会做，还会以为一直在追历史、不停地问
constexpr std::int64_t kMaxConfirmations = 50;
constexpr int kResetAfter = 3; // 连着这么多次对不上，就从头对
constexpr std::int64_t kMaxMarginS = 30 * 86'400;
constexpr std::int64_t kMaxGapS = 30 * 86'400; // 一段的时间跨度。再长一定是节点给错了
constexpr std::int64_t kLocateSlackS = 600;    // 起点找到差 10 分钟以内就行，多拉的事件不多

struct Event {
    enum class Kind : std::uint8_t { Swap, Mint, Burn } kind{};
    std::uint64_t block{}, log_index{};
    std::int64_t time_s{}; // 0：节点没给，要从区块头补
    SwapEvent swap;        // 只有 Swap 用
    std::int32_t lower{}, upper{};
    unsigned __int128 liquidity{}; // Mint、Burn 增减的量
};

Event parse_log(Json v, const Address& pool, const core::Instrument& instrument) {
    if (bool(v["removed"]))
        throw NodeError("节点返回了被回滚的日志");
    if (Address::parse(std::string_view(v["address"])) != pool)
        throw NodeError("节点返回了别的合约的日志");
    Event e{.block = hex_u64(v["blockNumber"]), .log_index = hex_u64(v["logIndex"])};
    if (Json t; v["blockTimestamp"].get(t) == simdjson::SUCCESS && !t.is_null())
        e.time_s = static_cast<std::int64_t>(std::min<std::uint64_t>(hex_u64(t), INT64_MAX));
    const simdjson::dom::array topics = v["topics"];
    const U256 topic = hex_word(topics.at(0));
    const Bytes data = hex_bytes(v["data"]);
    if (topic == kSwapTopic) {
        e.swap = decode_swap(data);
        (void)price_fixed(e.swap.sqrt_price, instrument); // 换算不出价格的，现在就拒绝
        return e;
    }
    const bool mint = topic == kMintTopic;
    if (!mint && topic != kBurnTopic)
        throw NodeError("节点返回了没有要的事件");
    e.kind = mint ? Event::Kind::Mint : Event::Kind::Burn;
    // mint 的 data 比 burn 多一个 sender 在最前面
    auto w = evm::decode_words(
        mint ? "(address,uint128,uint256,uint256)" : "(uint128,uint256,uint256)", data);
    e.liquidity = w[mint ? 1 : 0].to_u128();
    auto tick = [&](std::size_t i) {
        const U256 word = hex_word(topics.at(i));
        return static_cast<std::int32_t>(evm::decode_words("(int24)", word.be)[0].to_i128());
    };
    e.lower = tick(2);
    e.upper = tick(3);
    return e;
}

struct Bar {
    std::int64_t minute{};
    Int open, high, low, close; // √价格
    Int volume;                 // 基础币的最小单位
    unsigned __int128 liquidity{};
    std::uint64_t fee_block{}; // gas 价取哪个块的
    std::int64_t fee_time_s{};
    std::int64_t closed_by_s{}; // 哪个时间的块说明这一分钟走完了
};

// 事件 → K 线。逐句对应 research/chain/bars.py 的 build_bars 和 univ3.py 的 next_state。
struct Builder {
    struct State {
        Int price;
        unsigned __int128 liquidity{};
        std::int32_t tick{};
    };
    std::optional<State> state; // 第一笔兑换之前不知道
    std::int64_t minute = 0;    // 正在累计的分钟
    bool skip_first = true;     // 第一笔兑换所在的分钟不完整
    Int open, high, low, volume;
    std::uint64_t fee_block = 0; // 到现在为止最后一个有事件的块
    std::int64_t fee_time_s = 0;

    // 链已经走到 time_s：之前的分钟都收盘了。
    void advance(std::int64_t time_s, std::vector<Bar>& out) {
        for (; state && minute < time_s / 60; ++minute) {
            if (!skip_first)
                out.push_back({minute, open, high, low, state->price, volume, state->liquidity,
                               fee_block, fee_time_s, time_s});
            skip_first = false;
            open = high = low = state->price;
            volume = 0;
        }
    }

    void apply(const Event& e, std::vector<Bar>& out) {
        advance(e.time_s, out);
        fee_block = e.block;
        fee_time_s = e.time_s;
        if (e.kind == Event::Kind::Swap) {
            const SwapEvent& s = e.swap;
            if (!state) {
                minute = e.time_s / 60;
                open = high = low = s.sqrt_price;
                volume = 0;
            }
            state = {s.sqrt_price, s.liquidity, s.tick};
            high = std::max(high, s.sqrt_price);
            low = std::min(low, s.sqrt_price);
            const auto raw = static_cast<unsigned __int128>(s.amount0);
            volume += Int(s.amount0 < 0 ? -raw : raw); // 先转无符号再取负，最小的负数也不溢出
            return;
        }
        if (!state || state->tick < e.lower || state->tick >= e.upper)
            return; // 区间不包含现在的价格，不影响区间内流动性
        unsigned __int128& l = state->liquidity;
        if (e.kind == Event::Kind::Mint ? l + e.liquidity < l : l < e.liquidity)
            throw NodeError("流动性加减之后越界，漏了事件");
        l += e.kind == Event::Kind::Mint ? e.liquidity : -e.liquidity;
    }
};

} // namespace

struct Feed::Impl {
    // 拉回来了、但还缺区块时间的一段事件。补齐了才一起生效。
    struct Staged {
        Header to;
        std::vector<Event> events;
        std::optional<std::pair<Slot0, unsigned __int128>> check;
    };

    FeedConfig config;
    Address pool;
    md::BarSequence sequence;
    std::uint64_t chunk;

    std::optional<Header> head;
    std::optional<Header> at; // 处理到这个块为止。空就是还在找起点
    std::optional<Staged> staged;
    Builder builder;
    std::deque<Bar> bars; // 收盘了，等 gas 价
    struct Fee {
        std::int64_t time_s{}, base_fee{};
    };
    std::map<std::uint64_t, Fee> fees; // 问到的区块头

    // 找起点：时间在 target 之前、又不太早的一个块。先往回倍增，再对半找。
    std::int64_t margin_s = 60;
    std::optional<Header> lo, hi;
    std::uint64_t step = 0;

    int bad = 0; // 连着几次对不上了
    std::uint64_t resets = 0;

    explicit Impl(FeedConfig c)
        : config(std::move(c)), pool(Address::parse(config.pool)),
          sequence(config.instrument.id, config.bars_from_ns),
          chunk(static_cast<std::uint64_t>(config.log_chunk)) {
        core::validate(config.instrument);
        if (config.instrument.kind != core::Kind::Spot || config.bars_from_ns <= 0 ||
            config.confirmations < 0 || config.confirmations > kMaxConfirmations ||
            config.log_chunk <= 0)
            throw std::invalid_argument(
                "池子行情的配置不合理：品种、起始时间、确认块数（0 到 50）或分段大小");
    }

    void restart() {
        at.reset();
        staged.reset();
        builder = {};
        bars.clear();
        fees.clear();
        lo.reset();
        hi.reset();
        step = 0;
    }
    void start_over() {
        restart();
        head.reset(); // 见过的最新的块也可能是错的，留着它，后面正常的都会被当成落后
        margin_s = 60;
        ++resets;
    }

    // ---- 该问什么 ----

    std::int64_t target_s() const { return sequence.next_open_ns() / kNs - margin_s; }

    std::uint64_t locate_guess() const {
        if (lo)
            return lo->number + ((hi ? *hi : *head).number - lo->number) / 2;
        return head->number > step ? head->number - step : 1;
    }

    // 下一段处理到哪个块。没有新的可处理就是空。
    std::optional<std::uint64_t> next_to() const {
        const auto lag = static_cast<std::uint64_t>(config.confirmations);
        if (!head || !at || head->number < at->number + lag + 1)
            return std::nullopt;
        return std::min(at->number + chunk, head->number - lag);
    }

    std::set<std::uint64_t> missing_headers() const {
        std::set<std::uint64_t> out;
        auto want = [&](std::uint64_t block) {
            if (out.size() < kMaxHeaders && !fees.contains(block))
                out.insert(block);
        };
        if (staged)
            for (const Event& e : staged->events)
                if (e.time_s == 0)
                    want(e.block);
        for (const Bar& b : bars)
            want(b.fee_block);
        return out;
    }

    std::vector<Call> calls() const {
        std::vector<Call> out{get_block(kHead, {}),
                              eth_call(kHeadSlot0, pool, evm::encode_call("slot0()", {}))};
        if (!head)
            return out;
        const std::set<std::uint64_t> missing = missing_headers();
        if (!at) {
            out.push_back(get_block(kLocate, locate_guess()));
        } else if (const auto to = next_to(); to && !staged) {
            out.push_back(get_block(kTo, to));
            out.push_back(get_block(kFrom, at->number));
            out.push_back({kLogs, "eth_getLogs",
                           R"([{"address":")" + evm::to_hex(pool.bytes) + R"(","topics":[[")" +
                               evm::to_hex(kSwapTopic.be) + R"(",")" + evm::to_hex(kMintTopic.be) +
                               R"(",")" + evm::to_hex(kBurnTopic.be) + R"("]],"fromBlock":")" +
                               quantity(at->number + 1) + R"(","toBlock":")" + quantity(*to) +
                               "\"}]"});
            if (head->number - *to <= kStateDepth) {
                out.push_back(eth_call(kSlot0, pool, evm::encode_call("slot0()", {}), to));
                out.push_back(eth_call(kLiquidity, pool, evm::encode_call("liquidity()", {}), to));
            }
        }
        std::uint64_t id = kHeaders;
        for (std::uint64_t block : missing)
            out.push_back(get_block(id++, block));
        return out;
    }

    // ---- 收到了什么 ----

    void on_frame(std::int64_t recv_ts, std::string_view body, std::vector<core::Msg>& out) {
        const Replies r(body);
        on_head(r, recv_ts, out);
        for (auto it = r.all().lower_bound(kHeaders); it != r.all().end(); ++it) {
            const Header h = parse_header(r.at(it->first));
            fees[h.number] = {h.time_s, h.base_fee};
        }
        if (r.find(kLocate) && !at)
            on_located(parse_header(r.at(kLocate)));
        else if (r.find(kTo) && at && !staged)
            stage(r, recv_ts);
        if (staged)
            commit();
        release(recv_ts, out);
    }

    void on_head(const Replies& r, std::int64_t recv_ts, std::vector<core::Msg>& out) {
        const Header h = parse_header(r.at(kHead));
        check_not_ahead(h, recv_ts);
        const Slot0 now = parse_slot0(r.at(kHeadSlot0));
        const std::int64_t price = price_fixed(now.sqrt_price, config.instrument);
        // 一个地址后面常有好几台机器，差几个块是正常的，价格就不往回报了
        if (head && h.number < head->number) {
            if (head->number - h.number > kStateDepth)
                throw NodeError("节点落后了");
            return;
        }
        head = h;
        out.push_back(core::Bbo{.exch_ts = h.time_s * kNs,
                                .recv_ts = recv_ts,
                                .instrument_id = config.instrument.id,
                                .bid = price,
                                .bid_qty = 0, // 池子没有「挂了多少」
                                .ask = price,
                                .ask_qty = 0});
        if (step == 0)
            step =
                static_cast<std::uint64_t>(std::max<std::int64_t>(h.time_s - target_s(), 0) * 4) +
                1'000; // 每秒约 4 个块
    }

    void on_located(const Header& h) {
        if (h.time_s > target_s()) {
            if (h.number <= 1)
                throw std::invalid_argument("K 线的起点早于这条链的第一个块");
            hi = h;
            if (!lo)
                step *= 2;
        } else {
            lo = h;
        }
        if (lo && (target_s() - lo->time_s <= kLocateSlackS ||
                   (hi && hi->number <= lo->number + 1) || lo->number >= head->number)) {
            at = lo;
            builder = {};
        }
    }

    void stage(const Replies& r, std::int64_t recv_ts) {
        const Header to = parse_header(r.at(kTo));
        check_not_ahead(to, recv_ts); // 信了它，还没走完的分钟就会被收盘
        if (parse_header(r.at(kFrom)).hash != at->hash)
            throw NodeError("链回滚了：处理过的块换了内容");
        if (to.number <= at->number || to.number > head->number || to.time_s < at->time_s ||
            to.time_s - at->time_s > kMaxGapS)
            throw NodeError("节点给的块不是要的那个");
        if (const Reply* logs = r.find(kLogs); logs && !logs->ok()) {
            // 各家的说法不一样，都是「太多了」
            for (const char* text : {"exceeds limit", "returned more than", "range", "too many"})
                if (logs->error.find(text) != std::string::npos && chunk > 1) {
                    chunk /= 2;
                    return;
                }
        }
        Staged s{.to = to, .events = {}, .check = {}};
        for (Json log : simdjson::dom::array(r.at(kLogs)))
            s.events.push_back(parse_log(log, pool, config.instrument));
        auto key = [](const Event& e) { return std::pair(e.block, e.log_index); };
        std::ranges::sort(s.events, {}, key);
        for (std::size_t i = 0; i < s.events.size(); ++i) {
            const Event& e = s.events[i];
            if (e.block <= at->number || e.block > to.number ||
                (i > 0 && key(e) == key(s.events[i - 1])))
                throw NodeError("节点返回的日志重复，或者不在要的范围里");
        }
        if (r.find(kSlot0))
            s.check = {parse_slot0(r.at(kSlot0)),
                       one_word(r.at(kLiquidity), "(uint128)").to_u128()};
        staged = std::move(s);
    }

    void commit() {
        std::int64_t last = at->time_s;
        for (Event& e : staged->events) {
            auto it = fees.find(e.block);
            if (e.time_s == 0) {
                if (it == fees.end())
                    return; // 还缺区块头，下一次请求会要
                e.time_s = it->second.time_s;
            }
            if (e.time_s < last || e.time_s > staged->to.time_s) {
                staged.reset();
                throw NodeError("事件的时间倒退，或者和区块头对不上");
            }
            last = e.time_s;
        }
        // 在副本上算，核对过了才生效
        const Staged s = std::move(*staged);
        staged.reset();
        Builder next = builder;
        std::vector<Bar> closed;
        for (const Event& e : s.events)
            next.apply(e, closed);
        next.advance(s.to.time_s, closed);
        if (next.state && s.check &&
            (Slot0{next.state->price, next.state->tick} != s.check->first ||
             next.state->liquidity != s.check->second))
            throw NodeError("按事件推出来的池子状态和合约的不一样，漏了事件");
        // 起点之前太久没有成交：第一根完整的 K 线会晚于要的那一根，再往前找
        if (!builder.state) {
            const std::int64_t first = !closed.empty() ? closed.front().minute
                                       : next.state    ? next.minute + (next.skip_first ? 1 : 0)
                                                       : s.to.time_s / 60 + 1;
            if (first * kMinuteNs > sequence.next_open_ns()) {
                restart();
                margin_s *= 4;
                if (margin_s > kMaxMarginS)
                    throw std::invalid_argument("K 线起点之前 30 天池子都没有成交");
                return;
            }
        }
        builder = std::move(next);
        at = s.to;
        bars.insert(bars.end(), closed.begin(), closed.end());
        chunk = std::min(chunk * 2, static_cast<std::uint64_t>(config.log_chunk));
    }

    void release(std::int64_t recv_ts, std::vector<core::Msg>& out) {
        const core::Instrument& i = config.instrument;
        for (; !bars.empty(); bars.pop_front()) {
            const Bar& b = bars.front();
            auto fee = fees.find(b.fee_block);
            if (fee == fees.end())
                break;
            // 区块头和事件可能来自不同的机器，正好交叉核对，和 bars.py 一样
            if (fee->second.time_s != b.fee_time_s) {
                fees.erase(fee);
                throw NodeError("区块头和事件的时间对不上");
            }
            const Int unit = ten_to(i.pool.base_decimals - i.qty_exp);
            const std::int64_t close_ns = (b.minute + 1) * kMinuteNs;
            Kline k{.exch_ts = b.closed_by_s * kNs,
                    .recv_ts = recv_ts,
                    .open_time_ns = b.minute * kMinuteNs,
                    .instrument_id = i.id,
                    .backfill = recv_ts - close_ns > md::kKlineLateNs ? 1U : 0U,
                    .open = price_fixed(b.open, i),
                    .high = price_fixed(b.high, i),
                    .low = price_fixed(b.low, i),
                    .close = price_fixed(b.close, i),
                    .volume = to_i64(Int((b.volume * 2 + unit) / (unit * 2))), // 四舍五入
                    .liquidity = static_cast<double>(b.liquidity),
                    .gas_price_wei = fee->second.base_fee};
            std::vector<Kline> ready;
            sequence.push(k, ready);
            for (const Kline& x : ready)
                out.push_back(x);
        }
        // 只留还用得到的
        if (!staged)
            std::erase_if(fees, [&](const auto& x) {
                return x.first != builder.fee_block &&
                       std::ranges::none_of(bars,
                                            [&](const Bar& b) { return b.fee_block == x.first; });
            });
    }
};

Feed::Feed(FeedConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Feed::~Feed() = default;

Feed::Request Feed::request() const {
    const auto calls = impl_->calls();
    return {batch(calls), static_cast<int>(calls.size())};
}

void Feed::on_frame(std::int64_t recv_ts, std::string_view body, std::vector<core::Msg>& out) {
    try {
        impl_->on_frame(recv_ts, body, out);
        impl_->bad = 0;
    } catch (...) {
        if (++impl_->bad == kResetAfter) {
            impl_->start_over();
            impl_->bad = 0;
        }
        rethrow_as_node_error();
    }
}

bool Feed::busy() const {
    const Impl& i = *impl_;
    if (!i.head)
        return false;
    // 每次轮询大约 4 个块；差到上百个块说明在追历史
    return !i.at || i.staged || !i.missing_headers().empty() ||
           i.head->number - std::min(i.at->number, i.head->number) > kStateDepth;
}

std::int64_t Feed::head_time_s() const {
    return impl_->head ? impl_->head->time_s : 0;
}
std::uint64_t Feed::resets() const {
    return impl_->resets;
}
std::uint64_t Feed::conflicts() const {
    return impl_->sequence.conflicts();
}

} // namespace quant::venues::uniswap_v3

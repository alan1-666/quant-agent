#include "quant/venues/binance/gateway.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include "quant/core/clock.hpp"
#include "quant/core/fixed.hpp"
#include "quant/core/histogram.hpp"
#include "quant/md/bar_sequence.hpp"
#include "quant/md/staleness.hpp"
#include "quant/net/ws_client.hpp"
#include "quant/venues/binance/parser.hpp"
#include "quant/venues/post.hpp"

namespace quant::venues::binance {
namespace {

using core::mono_now_ns;
using core::OrderStatus;
using core::RejectReason;
using core::utc_now_ns;
using md::kMinuteNs;
using std::chrono::milliseconds;

constexpr std::int64_t kSec = 1'000'000'000;
constexpr std::int64_t kRecvWindowNs = std::chrono::nanoseconds(kRecvWindow).count();
// 官方上限是一条连接 1024 条流。流名写在网址里，太长的网址会被拒，所以少放一些、多开几条。
constexpr std::size_t kStreamsPerConn = 200;
// 收盘后先等推送，过了这么久还没来就用 REST 取。刚收盘时 REST 给的也可能还没定下来。
constexpr std::int64_t kBarSettleNs = 3 * kSec;
constexpr std::int64_t kHourNs = 60 * kMinuteNs;      // 结算都在整点
constexpr std::int64_t kFundingEveryNs = 8 * kHourNs; // 两次结算最多隔这么久，有的品种 1 或 4 小时
constexpr std::int64_t kKeepAliveNs = 30 * kMinuteNs; // listenKey 60 分钟过期
constexpr std::int64_t kKeepDoneNs = 60 * kMinuteNs;  // 结束的单留这么久，挡重复的回报

__attribute__((format(printf, 1, 2))) void warn(const char* format, ...) {
    std::fputs("[币安] ", stderr);
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
}

RejectReason reason_of(int code) {
    switch (code) {
    case -5022:
        return RejectReason::WouldCross;
    case -1121:
        return RejectReason::UnknownInstrument;
    case -2018: // 余额不够
    case -2019: // 保证金不够
    case -2024: // 持仓不够
    case -2027: // 超过当前杠杆允许的最大持仓
        return RejectReason::InsufficientFunds;
    case -4001:
    case -4002:
    case -4013:
    case -4014:
    case -4016:
    case -4024:
        return RejectReason::BadPrice;
    case -4003:
    case -4004:
    case -4005:
    case -4023:
        return RejectReason::BadQty;
    case -4164:
        return RejectReason::BelowMinNotional;
    default:
        return RejectReason::None;
    }
}

// 一张我们下的单。回报只由这里的状态推出来，和消息从哪条路、按什么顺序来没有关系。
struct Order {
    core::OrderRequest req;
    enum class Phase {
        Sending, // 交给客户端了，还没有结果（可能还在排队）
        Sent,    // 有结果了，或者结果不明
        Done,    // 最后一条回报已经发了
    } phase = Phase::Sending;
    bool held = false;  // 正在全撤，先不交给客户端
    bool acked = false; // 发过 New 或者成交回报
    bool cancel_wanted = false;
    bool query_wanted = false; // core 在等查单的回答
    bool not_found = false;    // 回过 NotFound。之后万一又有它的消息，照常处理
    bool checking = false, recheck = false;
    std::int64_t received_ns = 0;
    std::int64_t unknown_since = 0; // 下单结果不明是从什么时候开始的（单调时钟），0 = 没有不明
    std::int64_t order_id = 0;      // 币安的编号
    std::int64_t emitted = 0;       // 已经发出去的成交量
    std::int64_t executed = 0;      // 币安说的累计成交量。比 emitted 大，说明有成交还没拿到
    std::int64_t before = 0;        // 接管上一个进程的单时，已经成交的量。在快照里，不能再报
    std::optional<OrderStatus> final_status{}; // 撤销或拒绝。成交补齐之后才发
    std::int64_t final_ts = 0;
    std::set<std::int64_t> trades{}; // 发过的成交编号
    std::int64_t done_ns = 0;
    bool done() const { return phase == Phase::Done; }
};

struct Account {
    AccountConfig config;
    std::size_t index = 0; // 在 Client 里的下标

    bool started = false;           // 启动核对通过了
    bool refused = false;           // 启动核对没通过：不下单、不回快照，也不影响别的账户
    bool reduce_only = false;       // 启动之后设置被改坏了：只许减仓
    std::atomic<bool> ready{false}; // 用户数据流通着，断线期间的也补完了

    std::unique_ptr<net::WsClient> stream{};
    std::string listen_key{};       // stream 的网址里用的那个
    std::set<std::uint32_t> open{}; // 用户数据流开着的连接
    std::uint64_t epoch = 0;        // 每次重新恢复加一，用来认出过时的回调
    std::int64_t next_keep_alive = 0;

    std::map<std::uint64_t, Order> orders{};
    std::set<std::uint64_t> recovering{}; // 恢复时还没查完的单
    // 不是我们下的单的成交：（品种，成交编号）。编号只在一个品种内唯一
    std::set<std::pair<std::uint32_t, std::int64_t>> foreign_trades{};

    bool sweeping = false, sweep_failed = false; // 全撤
    bool swept = false;                          // 启动以来全撤过了
    std::optional<std::int64_t> pending_snapshot{};

    struct Countdown {
        std::int64_t next = 0;
        std::int64_t alarm = 0; // 到这时还没有应答就告警
        bool in_flight = false;
    };
    std::map<std::uint32_t, Countdown> countdowns{};
};

struct Bars {
    core::Instrument in;
    md::BarSequence seq;
    std::int64_t last_close = 0; // 0：一根都还没放出过
    bool in_flight = false;
    std::int64_t retry_at = 0, wait = 0; // 没补到东西，下次隔多久再查
};

// 资金费结算。启动时把 K 线起点以来的都补上；之后，推送里的「下次结算时间」跳到下一次，
// 说明上一次刚结算，这时去查实际费率。
struct Settlement {
    core::Funding last{};     // 最近一条推送
    bool history = false;     // 启动时的还没补完，这期间不放 K 线
    std::int64_t due = 0;     // 至少要查到这一次，0 = 现在不用查
    std::int64_t emitted = 0; // 这一次和更早的都不用再发；0 = 不知道
    std::int64_t retry_at = 0, wait = 0;
    std::int64_t since = 0;
    bool in_flight = false;
};

class BinanceGateway final : public Gateway {
public:
    explicit BinanceGateway(Config config)
        : cfg_(std::move(config)), parser_(cfg_.market.instruments) {
        validate();
        ClientConfig cc{.rest = cfg_.rest,
                        .ws_api = cfg_.ws_api,
                        .channel = cfg_.channel,
                        .instruments = cfg_.market.instruments};
        for (auto& a : cfg_.accounts) {
            cc.accounts.push_back(std::move(a.credentials));
            a.credentials = {};
        }
        // 这时 io 线程还没起，只是把第一个对时请求排上
        client_ = std::make_unique<Client>(io_, tls_, std::move(cc));
        symbols_ = index_symbols(cfg_.market.instruments);
        for (const auto& in : cfg_.market.instruments)
            instruments_.emplace(in.id, in);
        for (const auto& a : cfg_.accounts) {
            accounts_.push_back(std::make_unique<Account>());
            accounts_.back()->config = a;
            accounts_.back()->index = accounts_.size() - 1;
        }
    }
    ~BinanceGateway() override { stop(); }

    core::Venue venue() const override { return core::Venue::BinanceUm; }

    void start(EventSink& sink) override {
        if (sink_ != nullptr)
            throw std::logic_error("网关只能启动一次");
        sink_ = &sink;
        beat();
        started_mono_ = mono_now_ns();
        const std::int64_t now = utc_now_ns();
        std::vector<std::uint32_t> ids;
        for (const auto& in : cfg_.market.instruments) {
            ids.push_back(in.id);
            const std::int64_t from = cfg_.market.bars_from_ns != 0 ? cfg_.market.bars_from_ns
                                                                    : now / kMinuteNs * kMinuteNs;
            bars_.emplace(in.id, Bars{.in = in, .seq = md::BarSequence(in.id, from)});
            // 从起点往前一个周期查起：第一根线那时有效的费率，是起点之前结算的
            const std::int64_t before = cfg_.market.bars_from_ns - kFundingEveryNs;
            settlements_.emplace(
                in.id, cfg_.market.bars_from_ns == 0
                           ? Settlement{}
                           : Settlement{.history = true, .due = before, .emitted = before});
        }
        staleness_.emplace(venue(), ids, now);
        boost::asio::post(io_, [this] {
            open_market();
            for (auto& a : accounts_)
                check_settings(*a);
            tick();
        });
        thread_ = std::thread([this] { io_.run(); });
    }

    void stop() override {
        if (stopping_.exchange(true) || !thread_.joinable())
            return;
        boost::asio::post(io_, [this] {
            stopped_ = true; // 从这里开始不再给 sink 任何东西
            client_->stop();
            for (auto& s : market_)
                s->ws->stop();
            for (auto& a : accounts_)
                if (a->stream)
                    a->stream->stop();
            io_.stop();
        });
        thread_.join();
    }

    void send(const core::GatewayCmd& cmd) override {
        const auto it = std::find_if(accounts_.begin(), accounts_.end(), [&](const auto& a) {
            return a->config.account_id == cmd.account_id;
        });
        if (it == accounts_.end())
            throw std::invalid_argument("账户没配在币安网关里：" + std::to_string(cmd.account_id));
        if (!stopping_)
            poster_(io_, [this, a = it->get(), cmd, received = mono_now_ns()] {
                if (!stopped_)
                    on_cmd(*a, cmd, received);
            });
    }

    void post(std::function<void()> fn) override {
        if (!stopping_)
            poster_(io_, [this, fn = std::move(fn)] {
                if (!stopped_)
                    fn();
            });
    }

    std::int64_t heartbeat_ns() const override { return heartbeat_.load(); }

    void write_metrics(std::string& out) const override {
        const ClientStats& s = client_->stats();
        const auto count = [&](const char* name, const std::string& labels, std::uint64_t v,
                               const char* type = "counter") {
            type_line(out, name, type);
            out += std::string(name) + "{venue=\"binance_um\"" + labels + "} " + std::to_string(v) +
                   "\n";
        };
        const auto histogram = [&](const char* name, const core::Histogram& h,
                                   const std::string& labels = "") {
            type_line(out, name, "histogram");
            h.write_prometheus(out, name, "venue=\"binance_um\"" + labels);
        };
        const char* reconnects = "quant_gateway_reconnects_total";
        count(reconnects, ",stream=\"market\"", market_reconnects_);
        count(reconnects, ",stream=\"user\"", user_reconnects_);
        count(reconnects, ",stream=\"order\"", s.ws_api_reconnects);
        count("quant_gateway_rate_limited_total", "", s.limited);
        count("quant_gateway_bad_frames_total", "", bad_frames_);
        count("quant_gateway_bar_conflicts_total", "", bar_conflicts_);
        count("quant_gateway_unknown_orders_total", "", unknown_orders_);
        count("quant_gateway_deadman_failures_total", "", deadman_failures_);
        for (const auto& a : accounts_)
            count("quant_gateway_account_ready",
                  ",account=\"" + std::to_string(a->config.account_id) + "\"", a->ready ? 1 : 0,
                  "gauge");
        histogram("quant_gateway_queue_wait_seconds", s.queue_wait);
        histogram("quant_gateway_parse_seconds", parse_);
        const std::string channel =
            cfg_.channel == Channel::Rest ? ",channel=\"rest\"" : ",channel=\"ws_api\"";
        histogram("quant_gateway_sign_seconds", s.sign, channel);
        histogram("quant_gateway_order_rtt_seconds", s.order_rtt, channel);
    }

private:
    // ---- 基础 ----

    void validate() const {
        const auto& m = cfg_.market;
        if (m.instruments.empty())
            throw std::invalid_argument("币安网关没有配置品种");
        if (m.bars_from_ns < 0 || m.bars_from_ns % kMinuteNs != 0)
            throw std::invalid_argument("K 线的起点不在整分钟上");
        std::set<std::uint32_t> ids;
        for (const auto& a : cfg_.accounts) {
            if (!ids.insert(a.account_id).second)
                throw std::invalid_argument("账户重复：" + std::to_string(a.account_id));
            if (a.leverage <= 0)
                throw std::invalid_argument("账户 " + std::to_string(a.account_id) +
                                            " 没有填杠杆倍数");
        }
        if (cfg_.countdown < std::chrono::seconds(10))
            throw std::invalid_argument("死人开关至少 10 秒，太短了一次请求慢就会误撤");
        // 每分钟续期用掉的权重，最多占桶恢复量（1200）的一半
        const auto weight = static_cast<std::int64_t>(cfg_.accounts.size() * m.instruments.size()) *
                            10 * 4 * 60'000 / cfg_.countdown.count();
        if (weight > 600)
            throw std::invalid_argument("死人开关续期每分钟要 " + std::to_string(weight) +
                                        " 权重，太多了：把 countdown 调长，或者减少品种");
    }

    static void type_line(std::string& out, const std::string& name, const char* type) {
        // 几个网关会接着往同一段文本里写
        const std::string line = "# TYPE " + name + " " + type + "\n";
        if (out.find(line) == std::string::npos)
            out += line;
    }

    void beat() { heartbeat_.store(mono_now_ns(), std::memory_order_relaxed); }

    void later(milliseconds delay, std::function<void()> fn) {
        auto timer = std::make_shared<boost::asio::steady_timer>(io_, delay);
        timer->async_wait([this, timer, fn = std::move(fn)](boost::system::error_code ec) {
            if (!ec && !stopped_)
                fn();
        });
    }

    void emit(const core::Msg& msg) { sink_->on_event(msg); }
    void emit(std::vector<core::MdStatus>& list) {
        for (const auto& s : list)
            emit(core::Msg(s));
        list.clear();
    }

    void tick() {
        beat();
        const std::int64_t now = mono_now_ns();
        for (auto& [id, b] : bars_)
            fill_bars(b);
        for (auto& [id, s] : settlements_)
            fetch_settlement(id, s);
        for (auto& a : accounts_) {
            renew_countdowns(*a, now);
            if (a->started && a->stream && now >= a->next_keep_alive)
                keep_alive(*a);
            std::erase_if(a->orders, [&](const auto& kv) {
                return kv.second.done() && !kv.second.checking &&
                       now - kv.second.done_ns > kKeepDoneNs;
            });
        }
        update_connected(); // 里面顺带查各品种的行情有没有陈旧
        later(milliseconds(1000), [this] { tick(); });
    }

    // 场所级的状态：行情、下单、每个启用了的账户的用户数据流，全都通才算通。
    // 一个账户的流断了，别的账户也跟着停。约定里没有账户级的「不可用」，宁可多停几秒，
    // 也不能让那个账户在收不到成交的时候接着下单。
    void update_connected() {
        const bool reachable = client_->healthy();
        bool up = reachable && std::all_of(market_.begin(), market_.end(),
                                           [](const auto& s) { return !s->open.empty(); });
        for (const auto& a : accounts_)
            if (!a->refused)
                up = up && a->ready && !a->sweep_failed;
        std::vector<core::MdStatus> out;
        staleness_->set_connected(up, utc_now_ns(), out);
        emit(out);
        if (reachable)
            return;
        // 还在本地排队的新单撤回来。场所不可用期间 core 不会来查，留着的话，
        // 封禁解除或者重连之后，它们会带着老价格发出去。
        // 报「撤销」不报「拒绝」：不是交易所拒的，不该算进连续拒单的熔断
        for (auto& a : accounts_)
            for (auto& [id, o] : a->orders)
                if (o.phase == Order::Phase::Sending)
                    drop_unsent(*a, o, OrderStatus::Canceled);
    }

    // ---- 行情 ----

    struct MarketStream {
        std::uint32_t index;
        std::unique_ptr<net::WsClient> ws{};
        std::set<std::uint32_t> open{};
    };

    void open_market() {
        // 2026 年起行情按路径分开：盘口在 /public，K 线和标记价在 /market。
        // 订错路径不报错，只是一条数据都没有。
        std::vector<std::string> regular, book;
        for (const auto& in : cfg_.market.instruments) {
            std::string s = in.symbol;
            std::transform(s.begin(), s.end(), s.begin(), [](char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            });
            regular.push_back(s + "@kline_1m");
            regular.push_back(s + "@markPrice@1s");
            book.push_back(s + "@bookTicker");
        }
        for (const auto& [path, names] : {std::pair("/market", &regular), {"/public", &book}})
            for (std::size_t i = 0; i < names->size(); i += kStreamsPerConn) {
                std::string target = std::string(path) + "/stream?streams=";
                for (std::size_t j = i; j < std::min(i + kStreamsPerConn, names->size()); ++j)
                    target += (j == i ? "" : "/") + (*names)[j];
                open_market_stream(std::move(target));
            }
    }

    void open_market_stream(std::string target) {
        market_.push_back(std::make_unique<MarketStream>(
            MarketStream{.index = static_cast<std::uint32_t>(market_.size())}));
        MarketStream* s = market_.back().get();
        s->ws = std::make_unique<net::WsClient>(
            io_, tls_,
            net::WsConfig{.endpoint = cfg_.stream,
                          .target = std::move(target),
                          .rotate_after = std::chrono::hours(23)}, // 币安满 24 小时会断
            net::WsHandlers{
                .on_open =
                    [this, s](std::uint32_t conn) {
                        s->open.insert(conn);
                        for (auto& [id, b] : bars_)
                            fill_bars(b);
                        update_connected();
                    },
                .on_frame =
                    [this, s](std::uint32_t conn, std::int64_t recv_ts, std::string_view frame) {
                        beat();
                        if (cfg_.market.raw) // 高 8 位是第几条流，低 24 位是它的第几次连接
                            sink_->on_raw(recv_ts, s->index << 24 | (conn & 0xffffff),
                                          {frame.data(), frame.size()});
                        on_market(frame, recv_ts);
                    },
                .on_close =
                    [this, s](std::uint32_t conn, const std::string& why) {
                        if (stopped_)
                            return;
                        s->open.erase(conn);
                        if (s->open.empty()) {
                            bump(market_reconnects_);
                            warn("行情连接断开：%s", why.c_str());
                        }
                        update_connected();
                    }});
    }

    void on_market(std::string_view frame, std::int64_t recv_ts) {
        core::Msg msg;
        const std::int64_t begin = mono_now_ns();
        bool got = false;
        try {
            got = parser_.parse(frame, recv_ts, msg);
        } catch (const ParseError& e) {
            bump(bad_frames_);
            warn("丢掉一帧行情：%s", e.what());
        }
        parse_.record(mono_now_ns() - begin);
        if (!got)
            return;
        if (const auto* bar = std::get_if<core::Kline>(&msg)) {
            if (settlements_.at(bar->instrument_id).history)
                return; // 费率还没补完。这一根等会儿和历史线一起用 REST 补
            Bars& b = bars_.at(bar->instrument_id);
            push_bar(b, *bar);
            if (b.seq.gap()) { // 中间缺的早就收盘了，不用等
                b.retry_at = b.wait = 0;
                fill_bars(b);
            }
        } else if (const auto* bbo = std::get_if<core::Bbo>(&msg)) {
            // 换连接时两条连接都有数据，慢的那条不能把盘口往回拨
            std::int64_t& last = last_bbo_[bbo->instrument_id];
            if (bbo->exch_ts < last)
                return;
            last = bbo->exch_ts;
            emit(msg);
            std::vector<core::MdStatus> out;
            staleness_->on_bbo(bbo->instrument_id, recv_ts, out);
            emit(out);
        } else if (const auto* f = std::get_if<core::Funding>(&msg)) {
            on_funding(*f);
        }
    }

    void push_bar(Bars& b, const core::Kline& bar) {
        std::vector<core::Kline> out;
        if (b.seq.push(bar, out) == md::BarSequence::Result::Conflict) {
            bump(bar_conflicts_);
            warn("%s 同一分钟的 K 线两次内容不同，保留先来的：开盘时间 %lld", b.in.symbol.c_str(),
                 static_cast<long long>(bar.open_time_ns));
        }
        std::vector<core::MdStatus> status;
        for (const auto& k : out) {
            b.last_close = k.close;
            emit(core::Msg(k));
            staleness_->on_kline(k.instrument_id, k.open_time_ns, utc_now_ns(), status);
        }
        emit(status);
    }

    // 启动、重连、丢了一根，都是同一个动作：把「下一根」到「该有的最新一根」之间用 REST 补上。
    // 启动时先等费率补完：线先到的话，策略预热时会把「还没有费率」当成 0 记下来。
    void fill_bars(Bars& b) {
        if (settlements_.at(b.in.id).history)
            return;
        const std::int64_t from = b.seq.next_open_ns();
        const auto gap = b.seq.gap();
        // 用币安的时间算哪些已经收盘。本机时钟快了的话，会把没走完的那根当成收盘的
        const std::int64_t now = client_->server_now_ns();
        if (now == 0)
            return; // 还没对过时，下一秒再来
        const std::int64_t to = gap ? gap->to_ns : (now - kBarSettleNs) / kMinuteNs * kMinuteNs;
        if (b.in_flight || from >= to || mono_now_ns() < b.retry_at)
            return;
        b.in_flight = true;
        // 洞后面的那根（推送已经给了）也一起要：应答里有它、没有洞里的，才能断定洞里真的没有数据
        client_->klines(b.in.id, from, gap ? to + kMinuteNs : to,
                        [this, &b, from, to](Result<std::vector<core::Kline>> r) {
                            b.in_flight = false;
                            if (r.outcome == Outcome::Ok && !r.value.empty())
                                on_bars(b, r.value, from, to);
                            if (b.seq.next_open_ns() != from) {
                                b.wait = 0;
                                return fill_bars(b); // 一次最多 1000 根，没补完接着补
                            }
                            b.wait = std::clamp(b.wait * 2, 2 * kSec, 10 * kSec);
                            b.retry_at = mono_now_ns() + b.wait;
                            warn("%s 从 %lld 开始的 K 线没补到，%lld 秒后再查：%s",
                                 b.in.symbol.c_str(), static_cast<long long>(from),
                                 static_cast<long long>(b.wait / kSec),
                                 r.outcome == Outcome::Ok ? "交易所还没有" : r.error.c_str());
                        });
    }

    void on_bars(Bars& b, const std::vector<core::Kline>& list, std::int64_t from,
                 std::int64_t to) {
        if (b.last_close == 0 && list.front().open_time_ns > from) {
            // 要的起点比上市还早。从它的第一根开始，不编造上市前的
            warn("%s 没有起点那么早的 K 线，从 %lld 开始", b.in.symbol.c_str(),
                 static_cast<long long>(list.front().open_time_ns));
            b.seq = md::BarSequence(b.in.id, list.front().open_time_ns);
        }
        for (const auto& bar : list) {
            if (bar.open_time_ns < from)
                continue;
            // 后面的有了、中间的没有，说明那几分钟交易所真的没有数据（停机维护）。
            // 补平的：价格是上一根的收盘价，成交量 0
            while (b.last_close != 0 && b.seq.next_open_ns() < bar.open_time_ns) {
                core::Kline flat{.recv_ts = bar.recv_ts,
                                 .open_time_ns = b.seq.next_open_ns(),
                                 .instrument_id = bar.instrument_id,
                                 .backfill = 1};
                flat.open = flat.high = flat.low = flat.close = b.last_close;
                warn("%s 有一分钟交易所没有数据，补一根平的：%lld", b.in.symbol.c_str(),
                     static_cast<long long>(flat.open_time_ns));
                push_bar(b, flat);
            }
            if (bar.open_time_ns < to) // to 那根只当证据用：刚收盘的，REST 给的可能还没定下来
                push_bar(b, bar);
        }
    }

    void on_funding(const core::Funding& f) {
        Settlement& s = settlements_.at(f.instrument_id);
        if (f.exch_ts < s.last.exch_ts)
            return; // 换连接时慢的那条
        const bool first = s.last.exch_ts == 0;
        const std::int64_t before = s.last.next_ns;
        s.last = f;
        emit(core::Msg(f));
        // 到点了才算。交易所临时改结算间隔时，「下次」也会跳，那不是结算。
        // 第一条推送也查一次：启动之后、行情连上之前可能正好结算过，没有「跳」可看
        if (first || (f.next_ns != before && f.exch_ts >= before - kSec)) {
            s.due = first ? s.emitted : before;
            s.since = mono_now_ns();
            s.retry_at = s.wait = 0;
            fetch_settlement(f.instrument_id, s);
        }
    }

    void fetch_settlement(std::uint32_t id, Settlement& s) {
        const std::int64_t asked = client_->server_now_ns();
        if (s.due == 0 || s.in_flight || asked == 0 || mono_now_ns() < s.retry_at)
            return;
        s.in_flight = true;
        // 从上一次发过的之后查起：断线期间隔过去的那几次也能补上
        const std::int64_t from = s.emitted != 0 ? s.emitted + kMinuteNs : s.due - kMinuteNs;
        const std::int64_t started = asked - (mono_now_ns() - started_mono_); // 币安的钟
        client_->funding_rates(
            id, from, [this, id, &s, asked, started](Result<std::vector<core::Funding>> r) {
                s.in_flight = false;
                bool more = false;
                for (core::Funding& f : r.value) { // 没查成时是空的
                    if (f.next_ns <= s.emitted)
                        continue;
                    s.emitted = f.next_ns;
                    more = true;
                    // 启动之前就结算的是历史，只给策略看，账户不能当成刚结算的再记一笔
                    f.settled = f.next_ns > started ? 1 : 2;
                    f.index = f.settled == 1 ? s.last.index : 0;
                    emit(core::Msg(f));
                }
                const bool ok = r.outcome == Outcome::Ok;
                // 不会有比这更晚的结算。推送也带币安的时间：查询发出之后才过的整点，这次不算查过
                const std::int64_t hour = std::max(asked, s.last.exch_ts) / kHourNs * kHourNs;
                if (more && s.emitted < hour) { // 一次最多 200 条，接着要，直到没有新的
                    s.retry_at = s.wait = 0;
                    return fetch_settlement(id, s);
                }
                // 结算之后要过一会儿才查得到。所以刚过整点时「没有」不算数，这个点可能正好有一次。
                // K
                // 线也等：不等的话，整点收盘的那根会配上一次的费率，下回启动又配这一次的，同一分钟
                // 两次看到的不一样。这个点该不该有，不照上一次的间隔猜（交易所会临时改间隔）。
                // 真的没有结算时，过了整点一分钟再问一次就放，最多等一分多钟
                const bool unsure = s.emitted < hour && asked - hour < kMinuteNs;
                if (ok && !unsure && std::exchange(s.history, false))
                    fill_bars(bars_.at(id));
                if (ok && !unsure && s.emitted >= s.due) {
                    s.due = 0;
                    return;
                }
                // 越等越久：这个接口 5 分钟只让查 500 次。启动时 K 线在等它，不能等太久
                s.wait = std::clamp(s.wait * 2, 2 * kSec, s.history ? 10 * kSec : kMinuteNs);
                s.retry_at = mono_now_ns() + s.wait;
                if (s.history || mono_now_ns() - s.since > kMinuteNs) {
                    s.since = mono_now_ns();
                    warn("品种 %u 结算过的资金费率还没查到，%lld 秒后再查：%s", id,
                         static_cast<long long>(s.wait / kSec),
                         ok ? "交易所还没有" : r.error.c_str());
                }
            });
    }

    // ---- 账户：启动核对和用户数据流 ----

    void check_settings(Account& a) {
        client_->settings(a.index, [this, &a](Result<Settings> r) {
            if (r.outcome == Outcome::Rejected)
                return refuse(a, "币安拒绝了查询：" + r.error);
            if (r.outcome != Outcome::Ok) {
                warn("账户 %u 查设置失败，稍后再试：%s", a.config.account_id, r.error.c_str());
                return later(milliseconds(2000), [this, &a] { check_settings(a); });
            }
            if (const std::string problem = problems(a, r.value); !problem.empty())
                return refuse(a, problem);
            a.reduce_only = false; // 人工改回来了，会再收到一次设置变化
            if (!a.started) {
                a.started = true;
                renew_countdowns(a, mono_now_ns()); // 第一张单之前就挂上
                resume(a);
            }
        });
    }

    std::string problems(const Account& a, const Settings& s) const {
        std::string out;
        const auto add = [&](const std::string& text) { out += (out.empty() ? "" : "；") + text; };
        if (!s.can_trade)
            add("账户没有交易权限");
        if (s.hedge_mode)
            add("是双向持仓，要改成单向");
        if (s.multi_assets)
            add("开了联合保证金，要改成单币种");
        if (s.fee_burn)
            add("开了 BNB 抵扣手续费，手续费就不是 USDT 了，要关掉");
        for (const auto& in : cfg_.market.instruments) {
            const auto it = s.symbols.find(in.symbol);
            if (it == s.symbols.end()) {
                add(in.symbol + " 查不到设置");
                continue;
            }
            if (it->second.isolated != a.config.isolated)
                add(in.symbol + (it->second.isolated ? " 是逐仓，要全仓" : " 是全仓，要逐仓"));
            if (it->second.leverage != a.config.leverage)
                add(in.symbol + " 杠杆是 " + std::to_string(it->second.leverage) + "，要 " +
                    std::to_string(a.config.leverage));
        }
        return out;
    }

    // 启动时不符：这个账户不启用。启动之后才坏的：只许减仓，手里的仓位还得能平。
    void refuse(Account& a, const std::string& why) {
        (a.started ? a.reduce_only : a.refused) = true;
        warn("账户 %u %s：%s", a.config.account_id, a.started ? "只许减仓" : "不启用", why.c_str());
        update_connected();
    }

    // 用户数据流靠不住了：断了、key 要换，或者有一条没看懂。之前那次恢复里还在路上的应答
    // 全部作废，不能让它们把状态改回「通」。
    std::uint64_t unready(Account& a) {
        a.ready = false;
        a.recovering.clear();
        update_connected();
        return ++a.epoch;
    }

    // 流（重新）连上了，或者还没有流。先问账户现在有效的 listenKey：过期的 key 也连得上，
    // 只是一条数据都没有，所以和网址里的那个不一样就换。
    // 一样的话，把断开期间可能变了的单逐张查一遍，都查完才算恢复。
    void resume(Account& a) {
        client_->listen_key(a.index, [this, &a, epoch = unready(a)](Result<std::string> r) {
            if (epoch != a.epoch)
                return;
            if (r.outcome != Outcome::Ok) {
                warn("账户 %u 拿不到 listenKey，稍后再试：%s", a.config.account_id,
                     r.error.c_str());
                return later(milliseconds(1000), [this, &a, epoch] {
                    if (epoch == a.epoch)
                        resume(a);
                });
            }
            if (r.value != a.listen_key)
                return open_stream(a, r.value); // 连上之后会再来这里
            for (const auto& [id, o] : a.orders)
                if (!o.done() && !o.held)
                    a.recovering.insert(id);
            if (a.recovering.empty())
                return set_ready(a);
            for (const std::uint64_t id : std::set<std::uint64_t>(a.recovering))
                check(a, id);
        });
    }

    void open_stream(Account& a, const std::string& key) {
        a.open.clear();
        a.listen_key = key;
        a.next_keep_alive = mono_now_ns() + kKeepAliveNs;
        a.stream = std::make_unique<net::WsClient>(
            io_, tls_,
            net::WsConfig{.endpoint = cfg_.stream,
                          .target = "/private/ws/" + key,
                          .rotate_after = std::chrono::hours(23)},
            net::WsHandlers{.on_open =
                                [this, &a](std::uint32_t conn) {
                                    a.open.insert(conn);
                                    if (a.open.size() == 1) // 换连接时旧的还在，没有断过
                                        resume(a);
                                },
                            .on_frame = [this, &a](std::uint32_t, std::int64_t,
                                                   std::string_view frame) { on_user(a, frame); },
                            .on_close =
                                [this, &a](std::uint32_t conn, const std::string& why) {
                                    if (stopped_)
                                        return;
                                    a.open.erase(conn);
                                    if (!a.open.empty())
                                        return;
                                    bump(user_reconnects_);
                                    warn("账户 %u 的用户数据流断开：%s", a.config.account_id,
                                         why.c_str());
                                    unready(a);
                                }});
    }

    // key 过期了。旧的流先拆掉再要新 key：留着的话，它断线时会拿旧 key 自己连回去，
    // 和换 key 抢着改状态。
    void replace_stream(Account& a) {
        a.stream.reset();
        a.open.clear();
        a.listen_key.clear();
        resume(a);
    }

    void set_ready(Account& a) {
        a.ready = true;
        update_connected();
    }

    void keep_alive(Account& a) {
        a.next_keep_alive = mono_now_ns() + kKeepAliveNs;
        client_->listen_key(a.index, [this, &a, epoch = a.epoch](Result<std::string> r) {
            if (epoch != a.epoch)
                return;
            if (r.outcome != Outcome::Ok) {
                warn("账户 %u 的 listenKey 续期失败：%s", a.config.account_id, r.error.c_str());
                a.next_keep_alive = mono_now_ns() + 10 * kSec;
            } else if (r.value != a.listen_key) {
                warn("账户 %u 的 listenKey 已经不是原来那个", a.config.account_id);
                replace_stream(a);
            }
        });
    }

    void on_user(Account& a, std::string_view frame) {
        beat();
        UserEvent ev;
        try {
            ev = parse_user_event(frame, symbols_);
        } catch (const ParseError& e) {
            // 漏掉的可能是一笔成交。当作流断过处理：把活着的单都查一遍
            bump(bad_frames_);
            warn("账户 %u 有一条推送看不懂，重新核对挂单：%s", a.config.account_id, e.what());
            return resume(a);
        }
        switch (ev.kind) {
        case UserEvent::Kind::Order:
            return on_order_event(a, ev);
        case UserEvent::Kind::SettingsChanged:
            warn("账户 %u 的设置被改了，重新核对", a.config.account_id);
            return check_settings(a);
        case UserEvent::Kind::ListenKeyExpired:
            warn("账户 %u 的 listenKey 过期了", a.config.account_id);
            return replace_stream(a);
        case UserEvent::Kind::Other:
            return;
        }
    }

    // ---- 命令 ----

    void on_cmd(Account& a, const core::GatewayCmd& cmd, std::int64_t received) {
        beat();
        switch (cmd.kind) {
        case core::GatewayCmd::Kind::New:
            return on_new(a, cmd.order, received);
        case core::GatewayCmd::Kind::Cancel:
            return on_cancel(a, cmd.order, received);
        case core::GatewayCmd::Kind::CancelAll:
            return on_cancel_all(a);
        case core::GatewayCmd::Kind::Query:
            return on_query(a, cmd.order);
        case core::GatewayCmd::Kind::Snapshot:
            return on_snapshot(a, static_cast<std::int64_t>(cmd.order.cl_id));
        }
    }

    void on_new(Account& a, const core::OrderRequest& req, std::int64_t received) {
        if (a.orders.contains(req.cl_id)) {
            // 回「拒绝」会让 core 以为原来那张没了
            warn("账户 %u 的订单号 %llu 重复，后一张不发", a.config.account_id,
                 static_cast<unsigned long long>(req.cl_id));
            return;
        }
        const auto it = instruments_.find(req.instrument_id);
        RejectReason why = RejectReason::None;
        if (it == instruments_.end())
            why = RejectReason::UnknownInstrument;
        else if (req.price <= 0 || req.price % it->second.tick != 0)
            why = RejectReason::BadPrice;
        else if (req.qty <= 0 || req.qty % it->second.lot != 0)
            why = RejectReason::BadQty;
        // 没核对完设置的账户也不下单；正常情况下场所还没报通，core 不会发来
        if (why != RejectReason::None || !a.started || (a.reduce_only && !req.reduce_only))
            return report(a, req, OrderStatus::Rejected, utc_now_ns(), why);
        Order& o = a.orders[req.cl_id];
        o.req = req;
        o.received_ns = received;
        o.held = a.sweeping; // 正在全撤：现在发出去会被一起撤掉
        if (!o.held)
            place(a, o);
    }

    void place(Account& a, Order& o) {
        client_->place(
            a.index, o.req,
            [this, &a, id = o.req.cl_id](Result<OrderInfo> r) { on_placed(a, id, std::move(r)); },
            o.received_ns);
    }

    void on_placed(Account& a, std::uint64_t id, Result<OrderInfo> r) {
        Order& o = a.orders.at(id);
        if (o.phase == Order::Phase::Sending)
            o.phase = Order::Phase::Sent;
        const bool seen = o.order_id != 0; // 推送比应答先到
        switch (r.outcome) {
        case Outcome::Ok:
            apply(a, o, r.value);
            expect_fills(a, o);
            break;
        case Outcome::Rejected:
        case Outcome::NotSent:
            warn("账户 %u 的订单 %llu %s：%s", a.config.account_id,
                 static_cast<unsigned long long>(id),
                 r.outcome == Outcome::Rejected ? "被拒" : "没发出去", r.error.c_str());
            if (r.outcome == Outcome::NotSent)
                update_connected(); // 先报场所不可用，再报拒绝，免得马上又来一张
            if (seen)
                return check(a, id);
            o.final_status = OrderStatus::Rejected;
            o.final_ts = utc_now_ns();
            settle(a, o, reason_of(r.code));
            break;
        case Outcome::Unknown:
            // 可能已经成交。什么都不报，等 core 超时后来查
            bump(unknown_orders_);
            warn("账户 %u 的订单 %llu 结果不明：%s", a.config.account_id,
                 static_cast<unsigned long long>(id), r.error.c_str());
            if (!seen)
                o.unknown_since = mono_now_ns();
            update_connected();
            break;
        }
        if (o.cancel_wanted && !o.done())
            cancel(a, id, 0, 0);
    }

    void on_cancel(Account& a, const core::OrderRequest& req, std::int64_t received) {
        const auto it = a.orders.find(req.cl_id);
        if (it == a.orders.end() && instruments_.contains(req.instrument_id)) {
            // 上一个进程留下的单
            client_->cancel(
                a.index, req.instrument_id, req.cl_id,
                [this, &a, req](Result<OrderInfo> r) {
                    if (r.outcome == Outcome::Ok)
                        on_order_event(
                            a, {.kind = UserEvent::Kind::Order, .order = r.value, .trade = {}});
                    else if (r.outcome == Outcome::Rejected && r.code == kUnknownOrder)
                        report(a, req, OrderStatus::Rejected, utc_now_ns(),
                               RejectReason::UnknownOrder);
                    else
                        warn("撤单失败：%s", r.error.c_str());
                },
                received);
            return;
        }
        if (it == a.orders.end() || it->second.done())
            return report(a, req, OrderStatus::Rejected, utc_now_ns(), RejectReason::UnknownOrder);
        Order& o = it->second;
        if (o.phase == Order::Phase::Sending) {
            if (!drop_unsent(a, o, OrderStatus::Canceled))
                o.cancel_wanted = true; // 已经在路上了，等它有结果再撤
            return;
        }
        cancel(a, req.cl_id, 0, received);
    }

    // 撤单重复发没有害处，所以没回音时可以直接重来。
    void cancel(Account& a, std::uint64_t id, int attempt, std::int64_t received) {
        client_->cancel(
            a.index, a.orders.at(id).req.instrument_id, id,
            [this, &a, id, attempt](Result<OrderInfo> r) {
                const auto it = a.orders.find(id);
                if (it == a.orders.end() || it->second.done())
                    return;
                if (r.outcome == Outcome::Ok) {
                    apply(a, it->second, r.value);
                    return expect_fills(a, it->second);
                }
                if (r.outcome == Outcome::Rejected) {
                    // 多半是「没有这张单」：刚成交，或者已经撤了。查清楚到底怎么结束的
                    if (r.code != kUnknownOrder)
                        warn("撤单被拒：%s", r.error.c_str());
                    return check(a, id);
                }
                warn("撤单没有结果：%s", r.error.c_str());
                update_connected();
                if (attempt < 3)
                    later(milliseconds(200), [this, &a, id, attempt] {
                        const auto o = a.orders.find(id);
                        if (o != a.orders.end() && !o->second.done())
                            cancel(a, id, attempt + 1, 0);
                    });
            },
            received);
    }

    // 还没发出去的下单请求，拿掉并报最终状态。已经在路上就返回 false。
    bool drop_unsent(Account& a, Order& o, OrderStatus status) {
        if (!o.held && !client_->withdraw(a.index, o.req.cl_id))
            return false;
        o.held = false;
        o.final_status = status;
        o.final_ts = utc_now_ns();
        settle(a, o, RejectReason::None);
        return true;
    }

    void on_query(Account& a, const core::OrderRequest& req) {
        if (!instruments_.contains(req.instrument_id))
            return emit(core::Msg(core::NotFound{.recv_ts = utc_now_ns(),
                                                 .cl_id = req.cl_id,
                                                 .account_id = a.config.account_id,
                                                 .instrument_id = req.instrument_id}));
        const auto [it, fresh] = a.orders.try_emplace(req.cl_id);
        Order& o = it->second;
        if (fresh) {
            o.req = req;
            o.phase = Order::Phase::Sent;
        }
        if (o.phase == Order::Phase::Sending) {
            // 排队排到 core 都等超时了，价格已经旧了，不再发。它确定没发出去，可以放心说「拒绝」。
            // 已经在路上的不用管：几秒之内就有结果，core 到时候会再查
            drop_unsent(a, o, OrderStatus::Rejected);
            return;
        }
        if (o.done()) {
            // 最终状态已经发过了，正好和这次查询错开。撤销和拒绝再说一遍没有害处；
            // 成交不能再说，会算两遍
            if (o.final_status)
                report(a, o.req, *o.final_status, o.final_ts, RejectReason::None);
            return;
        }
        o.query_wanted = true;
        check(a, req.cl_id);
    }

    void on_snapshot(Account& a, std::int64_t id) {
        if (a.refused)
            return warn("账户 %u 没有启用，不回快照", a.config.account_id);
        if (a.sweeping) { // 撤完之前的快照没有意义
            a.pending_snapshot = id;
            return;
        }
        client_->snapshot(a.index, [this, &a, id](Result<Snapshot> r) {
            if (r.outcome != Outcome::Ok)
                return warn("账户 %u 的快照没拿到：%s", a.config.account_id, r.error.c_str());
            auto& list = r.value.positions;
            // 不在品种表里的持仓都用编号 0。同一个编号只能有一条，留一条就够让对账报警
            bool foreign = false;
            std::erase_if(list, [&](const Position& p) {
                if (p.instrument_id != 0)
                    return false;
                warn("账户 %u 里有不归我们管的持仓：%s", a.config.account_id, p.symbol.c_str());
                return std::exchange(foreign, true);
            });
            const std::int64_t now = utc_now_ns();
            emit(
                core::Msg(core::AccountState{.recv_ts = now,
                                             .snapshot_id = id,
                                             .account_id = a.config.account_id,
                                             .n_positions = static_cast<std::uint32_t>(list.size()),
                                             .wallet = r.value.account.wallet,
                                             .equity = r.value.account.equity,
                                             .maint_margin = r.value.account.maint_margin}));
            for (const Position& p : list)
                emit(core::Msg(core::PositionState{.recv_ts = now,
                                                   .snapshot_id = id,
                                                   .account_id = a.config.account_id,
                                                   .instrument_id = p.instrument_id,
                                                   .position = p.position,
                                                   .entry_price = p.entry_price,
                                                   .liq_price = p.liq_price}));
        });
    }

    // ---- 全撤 ----
    // 逐个品种撤，再拉一次全部挂单确认真的空了，不空就接着撤。有一步失败就报场所不可用。
    // 只是慢（品种多、网络远）不报：core 要等到快照才往下走，而撤完之前快照一直压着不回。
    // 报了反而坏事，core 一看到不可用就从撤单重来，每次都慢就永远做不完。
    //
    // 同样是为了能做完，重复的 CancelAll 必须便宜：启动后第一次每个品种都撤，不靠任何列表；
    // 之后只撤有我们活着的单的品种，其余的看核对那一步。

    void on_cancel_all(Account& a) {
        std::set<std::string> symbols;
        for (auto& [id, o] : a.orders) {
            if (o.phase == Order::Phase::Sending)
                drop_unsent(a, o, OrderStatus::Canceled);
            if (const auto in = instruments_.find(o.req.instrument_id);
                !o.done() && in != instruments_.end())
                symbols.insert(in->second.symbol);
        }
        if (a.sweeping)
            return; // 全撤开始之后的新单都压着没发，正在做的这一轮已经管到了
        if (!std::exchange(a.swept, true))
            for (const auto& in : cfg_.market.instruments)
                symbols.insert(in.symbol);
        a.sweeping = true;
        sweep(a, {symbols.begin(), symbols.end()});
    }

    void sweep(Account& a, std::vector<std::string> list) {
        if (list.empty())
            return verify_sweep(a);
        struct Round {
            std::size_t left;
            bool failed = false;
        };
        auto round = std::make_shared<Round>(Round{list.size()});
        for (const std::string& symbol : list)
            client_->cancel_all(a.index, symbol, [this, &a, round, list](Result<None> r) {
                if (r.outcome != Outcome::Ok) {
                    warn("账户 %u 全撤失败，接着重试：%s", a.config.account_id, r.error.c_str());
                    round->failed = true;
                    a.sweep_failed = true;
                    update_connected();
                }
                if (--round->left != 0)
                    return;
                if (round->failed)
                    later(milliseconds(1000), [this, &a, list] { sweep(a, list); });
                else
                    verify_sweep(a);
            });
    }

    void verify_sweep(Account& a) {
        // 还有下单请求在路上，或者结果不明、对方还可能受理：现在看是空的也不算数
        const std::int64_t now = mono_now_ns();
        for (const auto& [id, o] : a.orders)
            if ((o.phase == Order::Phase::Sending && !o.held) ||
                (o.unknown_since != 0 && now - o.unknown_since <= kRecvWindowNs + kSec))
                return later(milliseconds(200), [this, &a] { verify_sweep(a); });
        client_->open_orders(a.index, [this, &a](Result<std::vector<OrderInfo>> r) {
            if (r.outcome != Outcome::Ok) {
                warn("账户 %u 核对挂单失败，接着重试：%s", a.config.account_id, r.error.c_str());
                a.sweep_failed = true;
                update_connected();
                return later(milliseconds(1000), [this, &a] { verify_sweep(a); });
            }
            if (!r.value.empty()) {
                std::set<std::string> symbols;
                for (const auto& o : r.value)
                    symbols.insert(o.symbol);
                return sweep(a, {symbols.begin(), symbols.end()});
            }
            finish_sweep(a);
        });
    }

    void finish_sweep(Account& a) {
        a.sweeping = a.sweep_failed = false;
        for (auto& [id, o] : a.orders) {
            if (o.phase == Order::Phase::Sent)
                check(a, id); // 推送没到的，查出最终状态
            else if (std::exchange(o.held, false))
                place(a, o);
        }
        update_connected();
        if (const auto id = std::exchange(a.pending_snapshot, std::nullopt))
            on_snapshot(a, *id);
    }

    // ---- 死人开关 ----

    void renew_countdowns(Account& a, std::int64_t now) {
        if (!a.started)
            return;
        const std::int64_t quarter = std::chrono::nanoseconds(cfg_.countdown).count() / 4;
        int stuck = 0;
        for (const auto& in : cfg_.market.instruments) {
            auto& c = a.countdowns[in.id];
            if (c.in_flight) {
                // 被 429、418 挡着的请求留在队里等解封，一直没有结果，下面的失败分支等不到它
                if (now >= c.alarm) {
                    c.alarm = now + quarter;
                    bump(deadman_failures_);
                    ++stuck;
                }
                continue;
            }
            if (now < c.next)
                continue;
            c.in_flight = true;
            c.alarm = now + quarter;
            client_->countdown(a.index, in.id, cfg_.countdown,
                               [this, &a, &c, &in, quarter](Result<None> r) {
                                   c.in_flight = false;
                                   if (r.outcome == Outcome::Ok) {
                                       c.next = mono_now_ns() + quarter;
                                       return;
                                   }
                                   bump(deadman_failures_);
                                   warn("账户 %u 的 %s 死人开关续期失败：%s", a.config.account_id,
                                        in.symbol.c_str(), r.error.c_str());
                                   c.next = mono_now_ns() + kSec;
                               });
        }
        if (stuck != 0)
            warn("账户 %u 有 %d 个品种的死人开关续期一直没有结果，再续不上，挂单会被币安撤掉",
                 a.config.account_id, stuck);
    }

    // ---- 订单状态 → 回报 ----

    void report(const Account& a, const core::OrderRequest& req, OrderStatus status,
                std::int64_t ts, RejectReason why, const Trade* t = nullptr) {
        core::Exec e{.recv_ts = utc_now_ns(), .account_id = a.config.account_id};
        e.report = {.ts_ns = ts,
                    .cl_id = req.cl_id,
                    .instrument_id = req.instrument_id,
                    .status = status,
                    .reason = why,
                    .side = req.side};
        if (t != nullptr) {
            e.report.is_maker = t->is_maker;
            e.report.fill_price = t->price;
            e.report.fill_qty = t->qty;
            e.report.fee = t->fee;
        }
        emit(core::Msg(e));
    }

    void on_order_event(Account& a, const UserEvent& ev) {
        const OrderInfo& info = ev.order;
        if (info.instrument_id == 0)
            return; // 不归我们管的品种，对账会看到它的持仓
        if (info.cl_id == 0) {
            // 强平、自动减仓，或者有人手工下的单。持仓变了，把成交告诉 core（订单号 0），
            // 它会马上去对账
            if (ev.trade && a.foreign_trades.emplace(info.instrument_id, ev.trade->id).second) {
                warn("账户 %u 有一笔不是我们下的成交：%s", a.config.account_id,
                     info.symbol.c_str());
                Trade t = *ev.trade;
                fix_fee(a, instruments_.at(info.instrument_id), t);
                report(a, {.instrument_id = info.instrument_id, .side = info.side},
                       OrderStatus::PartiallyFilled, t.ts_ns, RejectReason::None, &t);
            }
            return;
        }
        auto it = a.orders.find(info.cl_id);
        if (it == a.orders.end()) {
            // 上一个进程留下的单：从现在开始跟，之前成交的部分在快照里
            it = a.orders.try_emplace(info.cl_id).first;
            Order& o = it->second;
            o.req = {.cl_id = info.cl_id,
                     .instrument_id = info.instrument_id,
                     .side = info.side,
                     .price = info.price,
                     .qty = info.qty};
            o.phase = Order::Phase::Sent;
            o.acked = true;
            o.before = o.emitted = info.executed - (ev.trade ? ev.trade->qty : 0);
        }
        Order& o = it->second;
        fill_in(o, info);
        if (ev.trade)
            on_trade(a, o, *ev.trade);
        apply(a, o, info);
        // 同一条流里的推送是按顺序来的，累计对不上说明前面漏了
        if (!o.done() && o.phase == Order::Phase::Sent && o.emitted < o.executed)
            check(a, info.cl_id);
    }

    void on_trade(Account& a, Order& o, Trade t) {
        if (!o.trades.insert(t.id).second)
            return;
        if (o.done() && !o.not_found) {
            // 最终状态都发了又冒出新的成交：不该有。照样报出去，持仓不能错
            warn("订单 %llu 结束之后又来了成交", static_cast<unsigned long long>(o.req.cl_id));
        }
        reopen(o);
        fix_fee(a, instruments_.at(o.req.instrument_id), t);
        o.acked = true;
        o.query_wanted = false;
        o.unknown_since = 0;
        o.emitted += t.qty;
        o.executed = std::max(o.executed, o.emitted);
        const bool full = o.emitted >= o.req.qty;
        report(a, o.req, full ? OrderStatus::Filled : OrderStatus::PartiallyFilled, t.ts_ns,
               RejectReason::None, &t);
        if (full)
            finish(o);
    }

    // 手续费不是 USDT：启动时查过 BNB 抵扣是关的，走到这里说明中途被人打开了。
    // 不知道折合多少，按没有折扣的费率估（偏多，不会少算），同时这个账户只许减仓。
    void fix_fee(Account& a, const core::Instrument& in, Trade& t) {
        if (t.fee_in_usdt)
            return;
        t.fee = core::mul_div_round(core::notional(t.price, in.price_exp, t.qty, in.qty_exp),
                                    t.is_maker ? in.maker_fee : in.taker_fee, core::kMoneyOne);
        t.fee_in_usdt = true;
        if (!a.reduce_only)
            refuse(a, "手续费扣的不是 USDT，BNB 抵扣被打开了");
    }

    // 只凭订单号查来的单，数量以交易所的为准：判断有没有全部成交要用。
    static void fill_in(Order& o, const OrderInfo& info) {
        if (o.req.qty == 0) {
            o.req.side = info.side;
            o.req.price = info.price;
            o.req.qty = info.qty;
        }
    }

    // 交易所说的订单状态（应答、推送、查单都走这里）。
    void apply(Account& a, Order& o, const OrderInfo& info) {
        if (o.done() && !o.not_found)
            return; // 迟到的，或者换连接时重复的
        reopen(o);
        fill_in(o, info);
        o.order_id = info.order_id;
        o.unknown_since = 0;
        o.executed = std::max(o.executed, info.executed);
        if (info.state == OrderInfo::State::Canceled || info.state == OrderInfo::State::Rejected) {
            o.final_status = info.state == OrderInfo::State::Canceled ? OrderStatus::Canceled
                                                                      : OrderStatus::Rejected;
            o.final_ts = info.ts_ns;
        } else if (!o.acked && o.executed == 0) {
            o.acked = true;
            o.query_wanted = false;
            report(a, o.req, OrderStatus::New, info.ts_ns, RejectReason::None);
        }
        settle(a, o, RejectReason::None);
    }

    void reopen(Order& o) {
        if (o.done())
            o.phase = Order::Phase::Sent;
        o.not_found = false;
    }

    // 撤销之类的最终状态，等成交都补齐了才能发：发了之后 core 就不再认这张单的成交。
    void settle(const Account& a, Order& o, RejectReason why) {
        if (o.done() || !o.final_status || o.emitted < o.executed)
            return;
        report(a, o.req, *o.final_status, o.final_ts, why);
        finish(o);
    }
    void finish(Order& o) {
        o.phase = Order::Phase::Done;
        o.query_wanted = false;
        o.done_ns = mono_now_ns();
    }

    // 应答说成交了而推送还没到：多半马上就到，等一秒，还没到就自己去查。
    void expect_fills(Account& a, const Order& o) {
        if (o.done() || o.emitted >= o.executed)
            return;
        later(milliseconds(1000), [this, &a, id = o.req.cl_id] {
            const auto it = a.orders.find(id);
            if (it != a.orders.end() && !it->second.done() &&
                it->second.emitted < it->second.executed)
                check(a, id);
        });
    }

    // 查一张单的现状，缺的成交补上。拿到确定的答案之前自己重试。
    void check(Account& a, std::uint64_t id) {
        Order& o = a.orders.at(id);
        if (o.checking) {
            o.recheck = true; // 正在路上的那次可能是旧的
            return;
        }
        o.checking = true;
        o.recheck = false;
        run_check(a, id);
    }
    void retry_check(Account& a, std::uint64_t id) {
        later(milliseconds(1000), [this, &a, id] { run_check(a, id); });
    }

    void run_check(Account& a, std::uint64_t id) {
        client_->query(
            a.index, a.orders.at(id).req.instrument_id, id, [this, &a, id](Result<OrderInfo> r) {
                Order& o = a.orders.at(id);
                if (r.outcome == Outcome::Ok) {
                    apply(a, o, r.value);
                    if (o.emitted < o.executed && !o.done())
                        return fetch_trades(a, id);
                    return end_check(a, id);
                }
                if (r.outcome != Outcome::Rejected || r.code != kNoSuchOrder) {
                    warn("查单 %llu 失败，稍后再查：%s", static_cast<unsigned long long>(id),
                         r.error.c_str());
                    return retry_check(a, id);
                }
                // 请求可能还在路上，过了对方受理的期限再查不到才是真没有
                if (o.unknown_since != 0 && mono_now_ns() - o.unknown_since <= kRecvWindowNs + kSec)
                    return retry_check(a, id);
                if (o.query_wanted && !o.done()) {
                    emit(core::Msg(core::NotFound{.recv_ts = utc_now_ns(),
                                                  .cl_id = id,
                                                  .account_id = a.config.account_id,
                                                  .instrument_id = o.req.instrument_id}));
                    finish(o);
                    o.not_found = true;
                } else if (!o.done()) {
                    warn("币安说没有订单 %llu", static_cast<unsigned long long>(id));
                }
                end_check(a, id);
            });
    }

    void fetch_trades(Account& a, std::uint64_t id) {
        const Order& now = a.orders.at(id);
        client_->trades(a.index, now.req.instrument_id, now.order_id,
                        [this, &a, id](Result<std::vector<Trade>> r) {
                            Order& o = a.orders.at(id);
                            if (r.outcome != Outcome::Ok) {
                                warn("查成交失败，稍后再查：%s", r.error.c_str());
                                return retry_check(a, id);
                            }
                            std::sort(r.value.begin(), r.value.end(),
                                      [](const Trade& x, const Trade& y) { return x.id < y.id; });
                            // 编号从小到大就是成交的先后，最前面的那些是接管之前的
                            std::int64_t before = o.before;
                            for (const Trade& t : r.value) {
                                if (t.order_id != o.order_id)
                                    continue;
                                if (before > 0)
                                    before -= t.qty;
                                else
                                    on_trade(a, o, t);
                            }
                            settle(a, o, RejectReason::None);
                            if (o.emitted < o.executed) // 成交列表比订单状态慢半拍
                                return retry_check(a, id);
                            end_check(a, id);
                        });
    }

    void end_check(Account& a, std::uint64_t id) {
        Order& o = a.orders.at(id);
        o.checking = false;
        if (o.recheck && !o.done())
            return check(a, id);
        // core 在等回答，而这次没有别的可报：单子还挂着
        if (std::exchange(o.query_wanted, false) && !o.done())
            report(a, o.req, OrderStatus::New, utc_now_ns(), RejectReason::None);
        if (a.recovering.erase(id) != 0 && a.recovering.empty() && !a.ready)
            set_ready(a);
    }

    static void bump(std::atomic<std::uint64_t>& c) { c.fetch_add(1, std::memory_order_relaxed); }

    Config cfg_;
    EventSink* sink_ = nullptr;
    std::atomic<bool> stopping_{false}; // 别的线程看的
    bool stopped_ = false;              // io 线程看的
    std::int64_t started_mono_ = 0;     // start 那一刻的单调时钟
    std::atomic<std::int64_t> heartbeat_{0};
    std::atomic<std::uint64_t> market_reconnects_{0}, user_reconnects_{0}, bad_frames_{0},
        bar_conflicts_{0}, unknown_orders_{0}, deadman_failures_{0};
    core::Histogram parse_;

    // 声明的顺序就是反着析构的顺序：连接先拆，io_context 和它用的池子最后拆
    Poster poster_;
    boost::asio::io_context io_{1};
    boost::asio::ssl::context tls_ = net::make_tls_context();
    FrameParser parser_;
    Symbols symbols_;
    std::map<std::uint32_t, core::Instrument> instruments_;
    std::map<std::uint32_t, Bars> bars_;
    std::map<std::uint32_t, Settlement> settlements_;
    std::map<std::uint32_t, std::int64_t> last_bbo_;
    std::optional<md::Staleness> staleness_;
    std::unique_ptr<Client> client_;
    std::vector<std::unique_ptr<Account>> accounts_;
    std::vector<std::unique_ptr<MarketStream>> market_;
    std::thread thread_;
};

} // namespace

std::unique_ptr<Gateway> make_gateway(Config config) {
    return std::make_unique<BinanceGateway>(std::move(config));
}

} // namespace quant::venues::binance

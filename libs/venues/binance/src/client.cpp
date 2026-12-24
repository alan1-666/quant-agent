#include "quant/venues/binance/client.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <nlohmann/json.hpp>

#include "quant/core/clock.hpp"
#include "quant/core/fixed.hpp"
#include "quant/net/http_client.hpp"
#include "quant/net/rate_limiter.hpp"
#include "quant/net/ws_client.hpp"

namespace quant::venues::binance {
namespace {

using core::mono_now_ns;
using core::utc_now_ns;
using nlohmann::json;
using std::chrono::milliseconds;

constexpr std::int64_t kSec = 1'000'000'000;
constexpr std::int64_t kMinute = 60 * kSec;

// 官方上限（2026-12-23，WebSocket API 文档里的应答样例）：每个 IP 每分钟 2400 权重；
// 每个账户 10 秒 300 单、每分钟 1200 单。桶的容量和恢复量各取一半，加起来才不会超。
constexpr std::int64_t kWeightLimit = 2400, kOrders10s = 300, kOrders1m = 1200;
// 补行情和查询时给撤单留出的权重。
constexpr std::int64_t kReserve = 300;
// 对时兼做探测：没有别的请求时，REST 整个不可用最多这么久就能发现。一次只要 1 权重。
constexpr std::int64_t kSyncEvery = 10 * kSec;
// 资金费率这个接口单独限频：每个 IP 5 分钟 500 次（2026-12-24 核实），不看权重。
constexpr std::int64_t kFundingBurst = 200, kFundingRefill = 250;
constexpr milliseconds kTradeTimeout{5'000};
constexpr int kTimestampOutside = -1021, kTooManyOrders = -1015;

// 数字小的先发。
enum Priority { kUrgent, kReduce, kNew, kQuery, kMarketData };
enum class Auth { None, Key, Signed };

using Params = std::vector<std::pair<std::string, std::string>>;

struct Raw {
    Outcome outcome = Outcome::Unknown;
    int code = 0;
    std::string error{};
    std::string body{};
    std::int64_t sent_utc = 0; // 交给连接的时刻，对时用
};

// 一条 HTTP 连接，一次一个请求。
struct Lane {
    std::unique_ptr<net::HttpClient> http{};
    bool busy = false;
};

struct Op {
    Priority priority = kQuery;
    Lane* lane = nullptr; // 空：走 WebSocket API
    std::int64_t weight = 1;
    std::size_t account = 0;
    Auth auth = Auth::Signed;
    std::string method{}, path{}; // 走 WebSocket API 时 method 是它的方法名，path 不用
    Params params{};
    milliseconds timeout{10'000};
    std::function<void(Raw)> done{};
    std::uint64_t place_id = 0; // 是下单请求时的 cl_id
    bool funding = false;       // 查资金费率，另有一个桶
    std::int64_t received_ns = 0;
    std::int64_t queued_ns = 0;
    bool retried = false; // 因为时钟偏了已经重来过一次
};

struct Account {
    Credentials cred;
    Lane order, cancel, query; // 分开三条，查询慢、下单没回音，都不挡撤单
    net::RateLimiter per_10s, per_1m;
    Account(Credentials c, std::int64_t now)
        : cred(std::move(c)), per_10s(kOrders10s / 2, kOrders10s / 2, 10 * kSec, now),
          per_1m(kOrders1m / 2, kOrders1m / 2, kMinute, now) {}
};

// 数量、价格写成十进制，去掉末尾多余的 0：我们存的小数位可能比交易所允许的多。
std::string decimal(std::int64_t raw, int exp) {
    std::string s = core::format_fixed(raw, exp);
    if (s.find('.') != std::string::npos) {
        s.erase(s.find_last_not_of('0') + 1);
        if (s.back() == '.')
            s.pop_back();
    }
    return s;
}

std::string join(const Params& params) {
    std::string s;
    for (const auto& [k, v] : params)
        s += (s.empty() ? "" : "&") + k + "=" + v;
    return s;
}

std::int64_t to_int(std::string_view text) {
    return core::parse_fixed(text, 0).value_or(-1);
}

// 币安的应答状态码 + 错误码 → 结果分类。
void classify(int status, int code, const std::string& msg, Raw& r) {
    r.code = code;
    if (status >= 200 && status < 300) {
        r.outcome = Outcome::Ok;
        return;
    }
    r.error = "HTTP " + std::to_string(status) + "，" + std::to_string(code) + "：" + msg;
    // 官方说 503 里有几种是「肯定没执行」，但只能靠报错文字区分，这里一律当不知道。
    // -1000、-1001、-1006、-1007 是「内部错误，执行没执行不清楚」；
    // -4116 是订单号重复，说明这个号的单已经在那边了，当成拒绝就会丢掉它。
    const bool unclear =
        code == -1000 || code == -1001 || code == -1006 || code == -1007 || code == -4116;
    r.outcome = status >= 400 && status < 500 && status != 408 && !unclear ? Outcome::Rejected
                                                                           : Outcome::Unknown;
}

template <class T, class Parse> std::function<void(Raw)> finish(Callback<T> cb, Parse parse) {
    return [cb = std::move(cb), parse = std::move(parse)](Raw r) {
        Result<T> out{.outcome = r.outcome, .code = r.code, .error = std::move(r.error)};
        if (r.outcome == Outcome::Ok) {
            try {
                out.value = parse(r.body);
            } catch (const ParseError& e) { // 执行了，但看不懂应答：只能去查
                out.outcome = Outcome::Unknown;
                out.error = e.what();
            }
        }
        cb(std::move(out));
    };
}
None ignore_body(const std::string&) {
    return {};
}

} // namespace

struct Client::Impl : std::enable_shared_from_this<Impl> {
    boost::asio::io_context& io;
    boost::asio::ssl::context& tls;
    ClientConfig config;
    Symbols symbols;
    std::map<std::uint32_t, core::Instrument> instruments;
    ClientStats stats;

    // 用 unique_ptr：里面的 Lane 被别处用指针指着，不能搬家。
    std::vector<std::unique_ptr<Account>> accounts;
    Lane market;
    net::RateLimiter weight, ws_weight; // 两边的权重是分开算的
    net::RateLimiter funding;
    net::RateLimiter gate;                               // 429、418 之后全部停发；平时等于没有
    std::map<std::pair<int, std::uint64_t>, Op> pending; // （优先级，先后）
    std::uint64_t next_seq = 0;
    boost::asio::steady_timer timer;
    bool pumping = false, pump_again = false, stopped = false;

    std::int64_t offset_ns = 0; // 币安的时间 − 本机的 UTC
    bool synced = false, syncing = false, reachable = true;
    std::int64_t next_sync = 0;

    struct Sent {
        Op op;
        std::uint64_t seq;
        std::uint32_t conn;
        std::int64_t deadline, sent_ns, window_1m, window_10s;
    };
    std::unique_ptr<net::WsClient> ws;
    std::set<std::uint32_t> ws_open; // 换连接时会有两条，用新的那条发
    std::map<std::uint64_t, Sent> ws_sent;
    std::uint64_t next_ws_id = 0;

    Impl(boost::asio::io_context& i, boost::asio::ssl::context& t, ClientConfig c)
        : io(i), tls(t), config(std::move(c)), symbols(index_symbols(config.instruments)),
          weight(kWeightLimit / 2, kWeightLimit / 2, kMinute, mono_now_ns()),
          ws_weight(kWeightLimit / 2, kWeightLimit / 2, kMinute, mono_now_ns()),
          funding(kFundingBurst, kFundingRefill, 5 * kMinute, mono_now_ns()),
          gate(1'000'000, 1'000'000, kSec, mono_now_ns()), timer(i) {
        for (const auto& in : config.instruments) {
            core::validate(in);
            if (in.venue != core::to_string(core::Venue::BinanceUm) ||
                in.kind != core::Kind::Perp || !in.symbol.ends_with("USDT") ||
                !std::all_of(in.symbol.begin(), in.symbol.end(),
                             [](unsigned char ch) { return std::isalnum(ch) != 0; }))
                throw std::invalid_argument("币安网关只接 USDT 本位永续：" + in.symbol);
            if (!instruments.emplace(in.id, in).second || symbols.at(in.symbol).id != in.id)
                throw std::invalid_argument("品种重复：" + in.symbol);
        }
        const auto connect = [&](Lane& lane) {
            lane.http = std::make_unique<net::HttpClient>(io, tls, config.rest);
        };
        connect(market);
        for (auto& cred : config.accounts) {
            for (const std::string* s : {&cred.api_key, &cred.secret})
                if (s->empty() || !std::all_of(s->begin(), s->end(), [](unsigned char ch) {
                        return std::isalnum(ch) != 0;
                    }))
                    throw std::invalid_argument("币安的凭证必须是非空的字母和数字"); // 不能带上内容
            accounts.push_back(std::make_unique<Account>(std::move(cred), mono_now_ns()));
            for (Lane* lane :
                 {&accounts.back()->order, &accounts.back()->cancel, &accounts.back()->query})
                connect(*lane);
        }
        config.accounts.clear();
    }

    void start() {
        if (config.channel == Channel::WsApi && !accounts.empty())
            ws = std::make_unique<net::WsClient>(
                io, tls,
                net::WsConfig{.endpoint = config.ws_api,
                              .target = "/ws-fapi/v1",
                              .rotate_after = std::chrono::hours(23)},
                net::WsHandlers{
                    .on_open =
                        [this](std::uint32_t conn) {
                            ws_open.insert(conn);
                            pump();
                        },
                    .on_frame = [this](std::uint32_t, std::int64_t,
                                       std::string_view frame) { on_ws_frame(frame); },
                    .on_close = [this](std::uint32_t conn,
                                       const std::string& why) { on_ws_close(conn, why); }});
        pump();
    }

    const core::Instrument& instrument(std::uint32_t id) const {
        const auto it = instruments.find(id);
        if (it == instruments.end())
            throw std::invalid_argument("品种不在币安网关的配置里：" + std::to_string(id));
        return it->second;
    }

    // ---- 排队和限频 ----

    void submit(Op op) {
        if (stopped)
            return;
        op.queued_ns = mono_now_ns();
        pending.emplace(std::pair(static_cast<int>(op.priority), next_seq++), std::move(op));
        pump();
    }

    // 能发的都发出去，发不了的算好什么时候再来看。回调里还会再提交，所以防重入。
    void pump() {
        if (stopped)
            return;
        if (pumping) {
            pump_again = true;
            return;
        }
        pumping = true;
        do {
            pump_again = false;
            pump_once();
        } while (pump_again && !stopped);
        pumping = false;
    }

    void pump_once() {
        const std::int64_t now = mono_now_ns();
        expire_ws(now);
        if (stopped)
            return;
        if (!syncing && now >= next_sync)
            sync_clock();

        std::int64_t wake = syncing ? now + kMinute : next_sync;
        const auto wait_for = [&](std::int64_t ns) {
            if (ns > 0)
                wake = std::min(wake, now + ns);
            return ns > 0;
        };
        // 前面的请求在等权重时，后面的不许插队把刚恢复的权重用掉
        bool weight_blocked = false, ws_weight_blocked = false;
        std::set<std::size_t> orders_blocked;

        for (auto it = pending.begin(); it != pending.end();) {
            const auto cur = it++;
            Op& op = cur->second;
            const bool is_ws = op.lane == nullptr;
            if (op.auth == Auth::Signed && !synced)
                continue; // 时间没对上，签了也会被拒
            if (is_ws ? ws_open.empty() : op.lane->busy)
                continue;
            if (wait_for(gate.wait_ns(1, now)))
                break;
            if (op.funding && wait_for(funding.wait_ns(1, now)))
                continue;
            net::RateLimiter& w = is_ws ? ws_weight : weight;
            bool& blocked = is_ws ? ws_weight_blocked : weight_blocked;
            if (op.weight > 0) {
                const std::int64_t reserve = op.priority >= kQuery ? kReserve : 0;
                if (blocked || wait_for(w.wait_ns(op.weight + reserve, now))) {
                    blocked = true;
                    continue;
                }
            }
            if (op.place_id != 0) {
                Account& a = *accounts[op.account];
                if (orders_blocked.contains(op.account) ||
                    wait_for(std::max(a.per_10s.wait_ns(1, now), a.per_1m.wait_ns(1, now)))) {
                    orders_blocked.insert(op.account);
                    continue;
                }
                a.per_10s.try_acquire(1, now);
                a.per_1m.try_acquire(1, now);
            }
            if (op.weight > 0)
                w.try_acquire(op.weight, now);
            if (op.funding)
                funding.try_acquire(1, now);
            gate.try_acquire(1, now);

            const std::uint64_t seq = cur->first.second;
            Op out = std::move(op);
            pending.erase(cur);
            if (is_ws)
                send_ws(std::move(out), seq);
            else
                send_http(std::move(out), seq);
        }

        for (const auto& [id, sent] : ws_sent) // 包括刚刚发出去的
            wake = std::min(wake, sent.deadline);
        timer.expires_after(std::chrono::nanoseconds(std::max<std::int64_t>(wake - now, 0)));
        timer.async_wait([self = shared_from_this()](boost::system::error_code ec) {
            if (!ec)
                self->pump();
        });
    }

    // 币安的计数窗口按它自己的整点重置。多算 0.2 秒，时钟差一点也不会提前放行。
    std::int64_t window_end(std::int64_t period) const {
        return mono_now_ns() + period -
               ((utc_now_ns() + offset_ns - kSec / 5) % period + period) % period;
    }

    std::string stamp() const { return std::to_string((utc_now_ns() + offset_ns) / 1'000'000); }

    void requeue(Op op, std::uint64_t seq) {
        pending.emplace(std::pair(static_cast<int>(op.priority), seq), std::move(op));
    }

    void settle_limits(const Op& op, bool is_ws) {
        if (op.weight > 0)
            (is_ws ? ws_weight : weight).on_done(op.weight);
        if (op.place_id != 0) {
            accounts[op.account]->per_10s.on_done(1);
            accounts[op.account]->per_1m.on_done(1);
        }
    }

    // 收到结果之后，两条通道共用的部分。
    void complete(Op op, std::uint64_t seq, int status, std::string_view retry_after, Raw r) {
        const std::int64_t now = mono_now_ns();
        if (status >= 500) // 是这一个请求的问题，还是整个不可用？马上探一下
            next_sync = std::min(next_sync, now);
        if (status == 429 || status == 418) {
            stats.limited.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[币安] 被限频：%s\n", r.error.c_str());
            if (r.code == kTooManyOrders) { // 只是这个账户下单太多，不影响撤单和别的账户
                accounts[op.account]->per_10s.on_response(status, retry_after, now);
                accounts[op.account]->per_1m.on_response(status, retry_after, now);
            } else {
                gate.on_response(status, retry_after, now);
                unreachable(); // 一个请求都发不出去，撤单也不行
            }
            requeue(std::move(op), seq);
            return pump();
        }
        if (r.code == kTimestampOutside && !op.retried) {
            // 本机时钟偏了。这个请求对方没有执行，对好时间再发一次
            std::fprintf(stderr, "[币安] 时间戳被拒，重新对时\n");
            op.retried = true;
            synced = false;
            next_sync = now;
            requeue(std::move(op), seq);
            return pump();
        }
        op.done(std::move(r));
        pump();
    }

    // 走不通了。用对时当探测，它成功了才算恢复。
    void unreachable() {
        reachable = false;
        next_sync = std::min(next_sync, mono_now_ns() + kSec);
    }

    // ---- REST ----

    void send_http(Op op, std::uint64_t seq) {
        const std::int64_t now = mono_now_ns();
        stats.queue_wait.record(now - op.queued_ns);
        net::HttpRequest req{.method = op.method, .timeout = op.timeout};
        std::string query = join(op.params);
        if (op.auth != Auth::None) {
            const Credentials& cred = accounts[op.account]->cred;
            req.headers.emplace_back("X-MBX-APIKEY", cred.api_key);
            if (op.auth == Auth::Signed) {
                query += (query.empty() ? "" : "&");
                query +=
                    "recvWindow=" + std::to_string(kRecvWindow.count()) + "&timestamp=" + stamp();
                query += "&signature=" + sign(cred.secret, query);
            }
        }
        // 参数全放查询串，正文为空。官方文档允许 POST、DELETE 这样写，签名只有一种拼法
        req.target = op.path + (query.empty() ? "" : "?" + query);
        if (op.received_ns != 0)
            stats.sign.record(mono_now_ns() - op.received_ns);
        Lane* lane = op.lane;
        lane->busy = true;
        lane->http->request(
            std::move(req), [this, op = std::move(op), seq, sent = mono_now_ns(),
                             sent_utc = utc_now_ns(), w1m = window_end(kMinute),
                             w10s = window_end(10 * kSec)](net::HttpResponse resp) mutable {
                if (resp.stopped || stopped)
                    return;
                op.lane->busy = false;
                on_http(std::move(op), seq, sent, sent_utc, w1m, w10s, std::move(resp));
            });
    }

    void on_http(Op op, std::uint64_t seq, std::int64_t sent, std::int64_t sent_utc,
                 std::int64_t w1m, std::int64_t w10s, net::HttpResponse resp) {
        const std::int64_t now = mono_now_ns();
        settle_limits(op, false);
        Raw r{.sent_utc = sent_utc};
        if (resp.outcome != net::Outcome::Ok) {
            unreachable();
            r.outcome = resp.outcome == net::Outcome::NotSent ? Outcome::NotSent : Outcome::Unknown;
            r.error = std::move(resp.error);
            op.done(std::move(r));
            return pump();
        }
        if (op.place_id != 0)
            stats.order_rtt.record(now - sent);
        const auto used = [&](const char* header, net::RateLimiter& limiter, std::int64_t limit,
                              std::int64_t window) {
            const std::string_view text = resp.header(header);
            if (const std::int64_t n = to_int(text); !text.empty() && n >= 0)
                limiter.on_used(n, limit, window, now);
        };
        used("X-MBX-USED-WEIGHT-1M", weight, kWeightLimit, w1m);
        if (op.place_id != 0) {
            used("X-MBX-ORDER-COUNT-10S", accounts[op.account]->per_10s, kOrders10s, w10s);
            used("X-MBX-ORDER-COUNT-1M", accounts[op.account]->per_1m, kOrders1m, w1m);
        }
        int code = 0;
        std::string msg;
        if (resp.status < 200 || resp.status >= 300)
            read_error(json::parse(resp.body, nullptr, false), code, msg);
        classify(resp.status, code, msg, r);
        r.body = std::move(resp.body);
        const std::string retry_after(resp.header("Retry-After"));
        complete(std::move(op), seq, resp.status, retry_after, std::move(r));
    }

    // 网关、防火墙的报错页不是 JSON，这时错误码是 0。
    static void read_error(const json& j, int& code, std::string& msg) {
        if (!j.is_object())
            return;
        if (const auto it = j.find("code"); it != j.end() && it->is_number_integer())
            code = it->get<int>();
        if (const auto it = j.find("msg"); it != j.end() && it->is_string())
            msg = it->get<std::string>();
    }

    void sync_clock() {
        syncing = true;
        Op op{.priority = kUrgent,
              .lane = &market,
              .auth = Auth::None,
              .method = "GET",
              .path = "/fapi/v1/time",
              .timeout = milliseconds(3'000)};
        op.done = [this](Raw r) { on_time(std::move(r)); };
        op.queued_ns = mono_now_ns();
        pending.emplace(std::pair(static_cast<int>(kUrgent), next_seq++), std::move(op));
    }

    void on_time(Raw r) {
        syncing = false;
        const std::int64_t before = r.sent_utc, took = utc_now_ns() - before;
        next_sync = mono_now_ns() + kSec;
        reachable = false; // 503、看不懂的应答都不算通
        if (r.outcome != Outcome::Ok) {
            std::fprintf(stderr, "[币安] 对时失败：%s\n", r.error.c_str());
            return;
        }
        std::int64_t server_ms = 0;
        try {
            server_ms = parse_server_time_ms(r.body);
        } catch (const ParseError& e) {
            std::fprintf(stderr, "[币安] 对时失败：%s\n", e.what());
            return;
        }
        reachable = true;
        // 误差最多是来回时间的一半，要远小于 recvWindow 才有用。
        // 一直这么慢的话也得用，总比没有强：只有已经对过时才嫌它慢
        if (synced && (took < 0 || took > 2 * kSec))
            return;
        offset_ns = server_ms * 1'000'000 - (before + took / 2);
        synced = true;
        next_sync = mono_now_ns() + kSyncEvery;
    }

    // ---- WebSocket API ----

    void send_ws(Op op, std::uint64_t seq) {
        const std::int64_t now = mono_now_ns();
        stats.queue_wait.record(now - op.queued_ns);
        const Credentials& cred = accounts[op.account]->cred;
        // json 对象按键名排序，正好是签名要的顺序。时间类的参数要写成数字，其余是字符串
        json params = json::object();
        for (const auto& [k, v] : op.params)
            params[k] = v;
        params["apiKey"] = cred.api_key;
        Params sorted;
        for (const auto& [k, v] : params.items())
            sorted.emplace_back(k, v.get<std::string>());
        const std::string ts = stamp(), window = std::to_string(kRecvWindow.count());
        sorted.emplace_back("recvWindow", window);
        sorted.emplace_back("timestamp", ts);
        std::sort(sorted.begin(), sorted.end());
        params["signature"] = sign(cred.secret, join(sorted));
        params["recvWindow"] = kRecvWindow.count();
        params["timestamp"] = to_int(ts);
        const std::uint64_t id = ++next_ws_id;
        const json msg{{"id", id}, {"method", op.method}, {"params", std::move(params)}};
        if (op.received_ns != 0)
            stats.sign.record(mono_now_ns() - op.received_ns);
        const std::uint32_t conn = *ws_open.rbegin();
        const std::int64_t sent = mono_now_ns();
        const std::int64_t deadline = sent + std::chrono::nanoseconds(op.timeout).count();
        if (!ws->send(conn, msg.dump())) {
            settle_limits(op, true);
            // 这里是在遍历 pending 的中间，回调可能会 withdraw，所以晚一步再回
            boost::asio::post(io, [self = shared_from_this(), op = std::move(op)] {
                if (!self->stopped)
                    op.done(Raw{.outcome = Outcome::NotSent, .error = "下单连接刚好断了"});
            });
            return;
        }
        ws_sent.emplace(id, Sent{std::move(op), seq, conn, deadline, sent, window_end(kMinute),
                                 window_end(10 * kSec)});
    }

    void on_ws_frame(std::string_view frame) {
        const json j = json::parse(frame, nullptr, false);
        const json* id = nullptr;
        if (j.is_object())
            if (const auto it = j.find("id"); it != j.end() && it->is_number_unsigned())
                id = &*it;
        const auto it = id ? ws_sent.find(id->get<std::uint64_t>()) : ws_sent.end();
        if (it == ws_sent.end()) {
            // 超时之后才到的应答也会落到这里：那张单已经按「不知道」在查了
            std::fprintf(stderr, "[币安] 下单连接上来了一条对不上请求的应答\n");
            return;
        }
        Sent s = std::move(it->second);
        ws_sent.erase(it);
        settle_limits(s.op, true);
        if (s.op.place_id != 0)
            stats.order_rtt.record(mono_now_ns() - s.sent_ns);

        Raw r;
        int status = 0, code = 0;
        std::string msg = "应答看不懂", retry_after;
        try {
            status = j.at("status").get<int>();
            if (const auto e = j.find("error"); e != j.end()) {
                read_error(*e, code, msg);
                // 解封的时刻，毫秒；REST 给的是还要等几秒
                const std::int64_t until =
                    e->value("data", json::object()).value("retryAfter", std::int64_t{0});
                if (until > 0)
                    retry_after = std::to_string(std::max<std::int64_t>(
                        until / 1000 - (utc_now_ns() + offset_ns) / kSec + 1, 0));
            }
            if (const auto res = j.find("result"); res != j.end())
                r.body = res->dump();
            for (const json& l : j.value("rateLimits", json::array()))
                on_ws_limit(l, s);
        } catch (const json::exception&) {
            status = 0; // 按「不知道」算
        }
        classify(status, code, msg, r);
        complete(std::move(s.op), s.seq, status, retry_after, std::move(r));
    }

    void on_ws_limit(const json& l, const Sent& s) {
        const auto type = l.at("rateLimitType").get<std::string>();
        const auto limit = l.at("limit").get<std::int64_t>();
        const auto count = l.at("count").get<std::int64_t>();
        const bool minute = l.at("interval") == "MINUTE" && l.at("intervalNum") == 1;
        const bool ten_sec = l.at("interval") == "SECOND" && l.at("intervalNum") == 10;
        if (limit <= 0 || count < 0 || !(minute || ten_sec))
            return;
        const std::int64_t now = mono_now_ns();
        if (type == "REQUEST_WEIGHT" && minute)
            ws_weight.on_used(count, limit, s.window_1m, now);
        else if (type == "ORDERS" && minute)
            accounts[s.op.account]->per_1m.on_used(count, limit, s.window_1m, now);
        else if (type == "ORDERS")
            accounts[s.op.account]->per_10s.on_used(count, limit, s.window_10s, now);
    }

    void on_ws_close(std::uint32_t conn, const std::string& why) {
        ws_open.erase(conn);
        if (stopped)
            return;
        stats.ws_api_reconnects.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[币安] 下单连接断开：%s\n", why.c_str());
        fail_ws([&](const Sent& s) { return s.conn == conn; }, "等应答时连接断了");
        pump();
    }
    void expire_ws(std::int64_t now) {
        fail_ws([&](const Sent& s) { return s.deadline <= now; }, "等应答超时");
    }
    template <class Pred> void fail_ws(Pred pred, const char* why) {
        std::vector<Op> failed;
        for (auto it = ws_sent.begin(); it != ws_sent.end();)
            if (pred(it->second)) {
                settle_limits(it->second.op, true);
                failed.push_back(std::move(it->second.op));
                it = ws_sent.erase(it);
            } else {
                ++it;
            }
        for (Op& op : failed)
            op.done(Raw{.outcome = Outcome::Unknown, .error = why});
    }

    // ---- 各个请求 ----

    // 下单、撤单：两条通道只差地址和方法名。
    Op trade_op(std::size_t account, bool is_place, Params params, std::int64_t received) {
        Op op{.account = account, .params = std::move(params), .timeout = kTradeTimeout};
        op.received_ns = received != 0 ? received : mono_now_ns();
        op.weight = is_place ? 0 : 1;
        if (config.channel == Channel::WsApi) {
            op.method = is_place ? "order.place" : "order.cancel";
        } else {
            op.lane = is_place ? &accounts.at(account)->order : &accounts.at(account)->cancel;
            op.method = is_place ? "POST" : "DELETE";
            op.path = "/fapi/v1/order";
        }
        return op;
    }
    Op query_op(std::size_t account, std::int64_t w, std::string path, Params params) {
        return {.lane = &accounts.at(account)->query,
                .weight = w,
                .account = account,
                .method = "GET",
                .path = std::move(path),
                .params = std::move(params)};
    }
    Op market_op(std::int64_t w, std::string path, Params params) {
        return {.priority = kMarketData,
                .lane = &market,
                .weight = w,
                .auth = Auth::None,
                .method = "GET",
                .path = std::move(path),
                .params = std::move(params)};
    }
};

Client::Client(boost::asio::io_context& io, boost::asio::ssl::context& tls, ClientConfig config)
    : impl_(std::make_shared<Impl>(io, tls, std::move(config))) {
    impl_->start();
}
Client::~Client() {
    stop();
}

void Client::stop() {
    Impl& m = *impl_;
    if (m.stopped)
        return;
    m.stopped = true;
    m.timer.cancel();
    m.market.http->stop();
    for (auto& a : m.accounts)
        for (Lane* lane : {&a->order, &a->cancel, &a->query})
            lane->http->stop();
    if (m.ws)
        m.ws->stop();
    m.pending.clear();
    m.ws_sent.clear();
}

bool Client::healthy() const {
    Impl& m = *impl_;
    // 封禁要单独看：封禁之前发出去的对时可能这时才回来，把 reachable 改回真
    return m.reachable && m.synced && m.gate.wait_ns(1, mono_now_ns()) == 0 &&
           (!m.ws || !m.ws_open.empty());
}
std::int64_t Client::server_now_ns() const {
    return impl_->synced ? utc_now_ns() + impl_->offset_ns : 0;
}
const ClientStats& Client::stats() const {
    return impl_->stats;
}

void Client::place(std::size_t account, const core::OrderRequest& o, Callback<OrderInfo> cb,
                   std::int64_t received_ns) {
    const core::Instrument& in = impl_->instrument(o.instrument_id);
    if (o.cl_id == 0)
        throw std::invalid_argument("订单号不能是 0");
    Params p{{"symbol", in.symbol},
             {"side", o.side == core::Side::Buy ? "BUY" : "SELL"},
             {"type", "LIMIT"},
             {"timeInForce", o.kind == core::OrderKind::PostOnly ? "GTX" : "IOC"},
             {"quantity", decimal(o.qty, in.qty_exp)},
             {"price", decimal(o.price, in.price_exp)},
             {"newClientOrderId", client_order_id(o.cl_id)},
             // 应答里直接带最终状态和成交量，推送丢了也能发现
             {"newOrderRespType", "RESULT"}};
    if (o.reduce_only)
        p.emplace_back("reduceOnly", "true");
    Op op = impl_->trade_op(account, true, std::move(p), received_ns);
    op.priority = o.reduce_only ? kReduce : kNew;
    op.place_id = o.cl_id;
    op.done = finish<OrderInfo>(std::move(cb), [m = impl_.get()](const std::string& body) {
        return parse_order(body, m->symbols);
    });
    impl_->submit(std::move(op));
}

bool Client::withdraw(std::size_t account, std::uint64_t cl_id) {
    return std::erase_if(impl_->pending, [&](const auto& kv) {
               return kv.second.place_id == cl_id && cl_id != 0 && kv.second.account == account;
           }) != 0;
}

void Client::cancel(std::size_t account, std::uint32_t instrument_id, std::uint64_t cl_id,
                    Callback<OrderInfo> cb, std::int64_t received_ns) {
    Op op = impl_->trade_op(account, false,
                            {{"symbol", impl_->instrument(instrument_id).symbol},
                             {"origClientOrderId", client_order_id(cl_id)}},
                            received_ns);
    op.priority = kUrgent;
    op.done = finish<OrderInfo>(std::move(cb), [m = impl_.get()](const std::string& body) {
        return parse_order(body, m->symbols);
    });
    impl_->submit(std::move(op));
}

void Client::cancel_all(std::size_t account, const std::string& symbol, Callback<None> cb) {
    impl_->submit({.priority = kUrgent,
                   .lane = &impl_->accounts.at(account)->cancel,
                   .account = account,
                   .method = "DELETE",
                   .path = "/fapi/v1/allOpenOrders",
                   .params = {{"symbol", symbol}},
                   .timeout = kTradeTimeout,
                   .done = finish<None>(std::move(cb), ignore_body)});
}

void Client::countdown(std::size_t account, std::uint32_t instrument_id, milliseconds t,
                       Callback<None> cb) {
    impl_->submit({.priority = kUrgent,
                   .lane = &impl_->accounts.at(account)->query, // 不占撤单的连接
                   .weight = 10,
                   .account = account,
                   .method = "POST",
                   .path = "/fapi/v1/countdownCancelAll",
                   .params = {{"symbol", impl_->instrument(instrument_id).symbol},
                              {"countdownTime", std::to_string(t.count())}},
                   .timeout = kTradeTimeout,
                   .done = finish<None>(std::move(cb), ignore_body)});
}

void Client::query(std::size_t account, std::uint32_t instrument_id, std::uint64_t cl_id,
                   Callback<OrderInfo> cb) {
    Op op = impl_->query_op(account, 1, "/fapi/v1/order",
                            {{"symbol", impl_->instrument(instrument_id).symbol},
                             {"origClientOrderId", client_order_id(cl_id)}});
    op.done = finish<OrderInfo>(std::move(cb), [m = impl_.get()](const std::string& body) {
        return parse_order(body, m->symbols);
    });
    impl_->submit(std::move(op));
}

void Client::open_orders(std::size_t account, Callback<std::vector<OrderInfo>> cb) {
    Op op = impl_->query_op(account, 40, "/fapi/v1/openOrders", {});
    op.priority = kUrgent; // 只有核对撤单撤干净没有时才用
    op.done =
        finish<std::vector<OrderInfo>>(std::move(cb), [m = impl_.get()](const std::string& body) {
            return parse_orders(body, m->symbols);
        });
    impl_->submit(std::move(op));
}

void Client::trades(std::size_t account, std::uint32_t instrument_id, std::int64_t order_id,
                    Callback<std::vector<Trade>> cb) {
    const core::Instrument& in = impl_->instrument(instrument_id);
    Op op = impl_->query_op(
        account, 5, "/fapi/v1/userTrades",
        {{"symbol", in.symbol}, {"orderId", std::to_string(order_id)}, {"limit", "1000"}});
    op.done = finish<std::vector<Trade>>(
        std::move(cb), [&in](const std::string& body) { return parse_trades(body, in); });
    impl_->submit(std::move(op));
}

void Client::snapshot(std::size_t account, Callback<Snapshot> cb) {
    // 先拿持仓（带均价和强平价），再拿账户总额。两个接口之间可能正好成交，
    // 差的这一点由 core 的对账规则挡（只在安静时比、连续两次才算数）。
    Op first = impl_->query_op(account, 5, "/fapi/v3/positionRisk", {});
    first.done = finish<std::vector<Position>>(
        [m = impl_.get(), account, cb = std::move(cb)](Result<std::vector<Position>> pos) {
            if (pos.outcome != Outcome::Ok)
                return cb({pos.outcome, {}, pos.code, std::move(pos.error)});
            Op second = m->query_op(account, 5, "/fapi/v3/account", {});
            second.done =
                finish<Snapshot>(cb, [positions = std::move(pos.value)](const std::string& body) {
                    return Snapshot{parse_account(body), positions};
                });
            m->submit(std::move(second));
        },
        [m = impl_.get()](const std::string& body) { return parse_positions(body, m->symbols); });
    impl_->submit(std::move(first));
}

void Client::settings(std::size_t account, Callback<Settings> cb) {
    // 三个接口接力，任何一个不成就整个不成。
    using Fill = std::function<void(const json&, Settings&)>;
    struct Step {
        std::string path;
        std::int64_t weight;
        Fill fill;
    };
    const auto steps = std::make_shared<const std::vector<Step>>(std::vector<Step>{
        {"/fapi/v1/accountConfig", 5,
         [](const json& j, Settings& s) {
             s.can_trade = j.at("canTrade").get<bool>();
             s.hedge_mode = j.at("dualSidePosition").get<bool>();
             s.multi_assets = j.at("multiAssetsMargin").get<bool>();
         }},
        {"/fapi/v1/symbolConfig", 5,
         [](const json& j, Settings& s) {
             for (const json& row : j)
                 s.symbols[row.at("symbol").get<std::string>()] = {
                     row.at("marginType").get<std::string>() == "ISOLATED",
                     row.at("leverage").get<int>()};
         }},
        {"/fapi/v1/feeBurn", 30,
         [](const json& j, Settings& s) { s.fee_burn = j.at("feeBurn").get<bool>(); }},
    });
    // 每一步的回调里提交下一步。自己引用自己用参数传，不让它把自己存住
    struct Runner {
        static void run(Impl* m, std::size_t account, decltype(steps) steps, std::size_t i,
                        Settings so_far, Callback<Settings> cb) {
            Op op = m->query_op(account, (*steps)[i].weight, (*steps)[i].path, {});
            op.done = finish<Settings>(
                [=](Result<Settings> r) {
                    if (r.outcome != Outcome::Ok || i + 1 == steps->size())
                        return cb(std::move(r));
                    run(m, account, steps, i + 1, std::move(r.value), cb);
                },
                [=](const std::string& body) {
                    Settings s = so_far;
                    try {
                        (*steps)[i].fill(json::parse(body), s);
                    } catch (const json::exception&) {
                        throw ParseError("币安的数据不对：账户设置");
                    }
                    return s;
                });
            m->submit(std::move(op));
        }
    };
    Runner::run(impl_.get(), account, steps, 0, {}, std::move(cb));
}

void Client::listen_key(std::size_t account, Callback<std::string> cb) {
    Op op = impl_->query_op(account, 1, "/fapi/v1/listenKey", {});
    op.priority = kUrgent;
    op.method = "POST";
    op.auth = Auth::Key;
    op.done = finish<std::string>(std::move(cb), parse_listen_key);
    impl_->submit(std::move(op));
}

void Client::klines(std::uint32_t instrument_id, std::int64_t from_ns, std::int64_t to_ns,
                    Callback<std::vector<core::Kline>> cb) {
    const core::Instrument& in = impl_->instrument(instrument_id);
    const std::int64_t n = std::min<std::int64_t>((to_ns - from_ns) / kMinute, 1000);
    if (n <= 0)
        throw std::invalid_argument("补 K 线的范围是空的");
    Op op = impl_->market_op(n < 100   ? 1
                             : n < 500 ? 2
                                       : 5,
                             "/fapi/v1/klines",
                             {{"symbol", in.symbol},
                              {"interval", "1m"},
                              {"startTime", std::to_string(from_ns / 1'000'000)},
                              {"endTime", std::to_string(to_ns / 1'000'000 - 1)}, // 两头都包含
                              {"limit", std::to_string(n)}});
    op.done = finish<std::vector<core::Kline>>(std::move(cb), [&in](const std::string& body) {
        return parse_klines(body, in, utc_now_ns());
    });
    impl_->submit(std::move(op));
}

void Client::funding_rates(std::uint32_t instrument_id, std::int64_t from_ns,
                           Callback<std::vector<core::Funding>> cb) {
    const core::Instrument& in = impl_->instrument(instrument_id);
    Op op = impl_->market_op(1, "/fapi/v1/fundingRate",
                             {{"symbol", in.symbol},
                              {"startTime", std::to_string(from_ns / 1'000'000)},
                              {"limit", std::to_string(kFundingPage)}});
    op.funding = true;
    op.done = finish<std::vector<core::Funding>>(std::move(cb), [&in](const std::string& body) {
        return parse_funding_rates(body, in, utc_now_ns());
    });
    impl_->submit(std::move(op));
}

} // namespace quant::venues::binance

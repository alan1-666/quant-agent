#include "quant/venues/hyperliquid/client.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "quant/core/clock.hpp"
#include "sign.hpp"

namespace quant::venues::hyperliquid {

using namespace std::chrono_literals;
using core::mono_now_ns;
using core::utc_now_ns;

namespace {

constexpr std::int64_t kMinuteNs = 60'000'000'000;
constexpr std::size_t kFillsPerPage = 2000; // userFillsByTime 一次最多给这么多
constexpr auto kInfoTimeout = 10s, kTradeTimeout = 5s;
constexpr std::int64_t kOrderGiveUpNs = 2'000'000'000;

// 收到完整响应但不是 200 的，正文里有原因；只留开头。
std::string http_error(const net::HttpResponse& r) {
    return "HTTP " + std::to_string(r.status) + "：" + r.body.substr(0, 200);
}

} // namespace

// ---- 限频 ----

Throttle::Throttle(boost::asio::io_context& io, int per_minute, core::Histogram* waited)
    : timer_(io), capacity_(per_minute / 2),
      // 桶在一分钟里最多放出「容量 + 恢复量」，两者各占一半
      limiter_(capacity_, per_minute / 2, kMinuteNs, mono_now_ns()), waited_(waited) {
    if (per_minute < kMinWeight || per_minute > kMaxWeight)
        throw std::invalid_argument("每分钟的权重要在 250 到 1200 之间：最重的一个请求要 104，"
                                    "官方上限 1200");
}

void Throttle::run(Priority priority, int weight, std::function<void(bool)> job) {
    const std::int64_t now = mono_now_ns();
    queues_[static_cast<std::size_t>(priority)].push_back(
        {weight, now, now + (priority == Priority::Order ? kOrderGiveUpNs : kMinuteNs),
         std::move(job)});
    pump();
}

void Throttle::on_response(int status, std::string_view retry_after) {
    if (status == 429 || status == 418)
        limited_.fetch_add(1, std::memory_order_relaxed);
    limiter_.on_response(status, retry_after, mono_now_ns());
}

void Throttle::pump() {
    for (;;) {
        const std::int64_t now = mono_now_ns();
        std::int64_t wake = INT64_MAX;
        std::deque<Job>* next = nullptr;
        for (auto& q : queues_) {
            // 同一档里大家的期限一样长，先来的先到期
            if (!q.empty() && q.front().give_up_ns <= now) {
                auto job = std::move(q.front().run);
                q.pop_front();
                job(false);
                return pump(); // 回调里可能又排了新的，重新看一遍
            }
            if (!q.empty()) {
                wake = std::min(wake, q.front().give_up_ns);
                if (!next)
                    next = &q;
            }
        }
        if (!next)
            return;
        // 先还欠的权重；撤单不等它
        const bool pay = debt_ > 0 && next != &queues_[0];
        const std::int64_t weight =
            pay ? std::min<std::int64_t>(debt_, capacity_) : next->front().weight;
        if (!limiter_.try_acquire(weight, now)) {
            wake = std::min(wake, now + limiter_.wait_ns(weight, now));
            timer_.expires_after(std::chrono::nanoseconds(wake - now));
            timer_.async_wait([this](const boost::system::error_code& ec) {
                if (!ec)
                    pump();
            });
            return;
        }
        if (pay) {
            debt_ -= weight;
            continue;
        }
        Job job = std::move(next->front());
        next->pop_front();
        if (waited_)
            waited_->record(now - job.since_ns);
        job.run(true);
    }
}

// ---- 客户端 ----

Client::Client(boost::asio::io_context& io, boost::asio::ssl::context& tls,
               const ClientConfig& config, Throttle& throttle, const Account* account,
               ClientMetrics* metrics)
    : throttle_(throttle), account_(account), metrics_(metrics), mainnet_(config.mainnet),
      info_(io, tls, config.api), trade_(io, tls, config.api), cancel_(io, tls, config.api) {
    validate(config);
}

void validate(const ClientConfig& config) {
    // 签名里的网和地址对不上，交易所只会报「用户不存在」，很难看出原因
    if ((config.api.host == "api.hyperliquid.xyz" && !config.mainnet) ||
        (config.api.host == "api.hyperliquid-testnet.xyz" && config.mainnet))
        throw std::invalid_argument("Hyperliquid 的地址和 mainnet 对不上");
}

void Client::stop() {
    alive_.reset(); // 之后的响应和排队的任务都不再回调
    info_.stop();
    trade_.stop();
    cancel_.stop();
}

template <class T, class F>
void Client::info(std::string body, int weight, Callback<T> cb, F parse,
                  Throttle::Priority priority) {
    const bool urgent = priority == Throttle::Priority::Cancel;
    net::HttpClient& http = urgent ? cancel_ : info_;
    const auto timeout = urgent ? kTradeTimeout : kInfoTimeout; // 后面可能有单张的撤单在等
    throttle_.run(priority, weight,
                  [this, &http, timeout, alive = std::weak_ptr(alive_), body = std::move(body),
                   cb = std::move(cb), parse = std::move(parse)](bool go) {
                      if (alive.expired())
                          return;
                      if (!go)
                          return cb({Status::NotSent, {}, "限频排队太久"});
                      http.request({.method = "POST",
                                    .target = "/info",
                                    .headers = {{"Content-Type", "application/json"}},
                                    .body = body,
                                    .timeout = timeout},
                                   [this, alive, cb, parse](net::HttpResponse r) {
                                       if (alive.expired())
                                           return;
                                       Result<T> out;
                                       if (r.outcome != net::Outcome::Ok) {
                                           out.error = r.error;
                                           return cb(std::move(out));
                                       }
                                       throttle_.on_response(r.status, r.header("Retry-After"));
                                       if (r.status != 200) {
                                           out.error = http_error(r);
                                           return cb(std::move(out));
                                       }
                                       try {
                                           out.value = parse(std::string_view(r.body));
                                           out.status = Status::Ok;
                                       } catch (const ParseError& e) {
                                           out.error = e.what();
                                       }
                                       cb(std::move(out));
                                   });
                  });
}

template <class T> bool Client::need_universe(const Callback<T>& cb, std::function<void()> again) {
    if (!universe_.empty())
        return false;
    load_universe([cb, again = std::move(again)](Result<Nothing> r) {
        if (!r.ok())
            return cb({r.status, {}, "拉品种表失败：" + r.error});
        again();
    });
    return true;
}

void Client::exchange(net::HttpClient& http, Throttle::Priority priority, int weight,
                      std::function<std::string(std::uint64_t)> body, Callback<ExchangeReply> cb,
                      std::function<bool()> before_send, std::int64_t since_ns) {
    if (!account_)
        throw std::logic_error("这个客户端没有账户，不能交易");
    const bool order = priority == Throttle::Priority::Order;
    throttle_.run(
        priority, weight,
        [this, &http, alive = std::weak_ptr(alive_), body = std::move(body), cb = std::move(cb),
         before_send = std::move(before_send), measure = order && metrics_,
         since = since_ns > 0 ? since_ns : mono_now_ns()](bool go) {
            if (alive.expired())
                return;
            if (!go)
                return cb({Status::NotSent, {}, "限频排队太久"});
            if (before_send && !before_send())
                return cb({Status::NotSent, {}, "发出之前已经撤了"});
            // 编号取毫秒时间，同一毫秒里的往后加一：交易所要求不重复，而且要在当前时间附近。
            // 到真要发的时候才取，免得排队之后变旧
            last_nonce_ =
                std::max(last_nonce_ + 1, static_cast<std::uint64_t>(utc_now_ns() / 1'000'000));
            http.request({.method = "POST",
                          .target = "/exchange",
                          .headers = {{"Content-Type", "application/json"}},
                          .body = body(last_nonce_),
                          .timeout = kTradeTimeout},
                         [this, &http, alive, cb, measure, since,
                          handed = mono_now_ns()](net::HttpResponse r) {
                             if (alive.expired())
                                 return;
                             // 交给 http 不等于写出去了：前一个请求的回答没收完，这一个还在排队
                             const std::int64_t now = mono_now_ns();
                             const std::int64_t sent = std::max(handed, trade_free_ns_);
                             if (&http == &trade_)
                                 trade_free_ns_ = now;
                             if (measure && r.outcome != net::Outcome::NotSent)
                                 metrics_->sign.record(sent - since);
                             Result<ExchangeReply> out;
                             if (r.outcome != net::Outcome::Ok) {
                                 out.status = r.outcome == net::Outcome::NotSent ? Status::NotSent
                                                                                 : Status::Unknown;
                                 out.error = r.error;
                                 return cb(std::move(out));
                             }
                             if (measure)
                                 metrics_->round_trip.record(now - sent);
                             throttle_.on_response(r.status, r.header("Retry-After"));
                             if (r.status != 200) {
                                 // 4xx 是没受理；5xx 可能已经执行了
                                 out.status = r.status >= 400 && r.status < 500 ? Status::Refused
                                                                                : Status::Unknown;
                                 out.error = http_error(r);
                                 return cb(std::move(out));
                             }
                             try {
                                 out.value = parser_.exchange(r.body);
                                 out.status = out.value.ok ? Status::Ok : Status::Refused;
                                 out.error = out.value.error;
                             } catch (const ParseError& e) {
                                 out.error = e.what();
                             }
                             cb(std::move(out));
                         });
        });
}

// ---- 公开 ----

void Client::load_universe(Callback<Nothing> cb) {
    info<Nothing>(R"({"type":"meta"})", 20, std::move(cb), [this](std::string_view b) {
        universe_ = parser_.universe(b);
        return Nothing{};
    });
}

void Client::candles(const core::Instrument& in, std::int64_t from_ms, std::int64_t to_ms,
                     Callback<std::vector<core::Kline>> cb) {
    const std::int64_t bars = std::clamp<std::int64_t>((to_ms - from_ms) / 60'000 + 1, 1, 5000);
    Action req{
        {"type", "candleSnapshot"},
        {"req",
         {{"coin", in.symbol}, {"interval", "1m"}, {"startTime", from_ms}, {"endTime", to_ms}}}};
    info<std::vector<core::Kline>>(
        req.dump(), 20 + static_cast<int>(bars / 60 + 1), std::move(cb),
        [this, in](std::string_view b) { return parser_.candles(b, in, utc_now_ns()); });
}

void Client::funding(const std::string& coin, std::int64_t from_ms,
                     Callback<std::vector<std::pair<std::int64_t, std::int64_t>>> cb) {
    Action req{{"type", "fundingHistory"}, {"coin", coin}, {"startTime", from_ms}};
    info<std::vector<std::pair<std::int64_t, std::int64_t>>>(
        req.dump(), 21, std::move(cb), [this](std::string_view b) {
            auto rows = parser_.funding(b);
            throttle_.owe(static_cast<int>(rows.size() / 20)); // 每 20 条另计 1
            return rows;
        });
}

// ---- 账户 ----

std::string Client::user_query(const char* type) const {
    if (!account_)
        throw std::logic_error("这个客户端没有账户");
    return Action{{"type", type}, {"user", evm::to_hex(account_->query_address().bytes)}}.dump();
}

void Client::account(Callback<AccountSnapshot> cb) {
    if (need_universe<AccountSnapshot>(cb, [this, cb] { account(cb); }))
        return;
    info<AccountSnapshot>(user_query("clearinghouseState"), 2, std::move(cb),
                          [this](std::string_view b) { return parser_.account(b, universe_); });
}

void Client::order_status(std::uint64_t cl_id, Callback<std::optional<OrderUpdate>> cb) {
    if (need_universe<std::optional<OrderUpdate>>(cb, [=, this] { order_status(cl_id, cb); }))
        return;
    Action req = Action::parse(user_query("orderStatus"));
    req["oid"] = cloid_of(cl_id);
    info<std::optional<OrderUpdate>>(req.dump(), 2, std::move(cb), [this](std::string_view b) {
        return parser_.order_status(b, universe_);
    });
}

void Client::actions_left(Callback<std::int64_t> cb) {
    info<std::int64_t>(user_query("userRateLimit"), 20, std::move(cb),
                       [this](std::string_view b) { return parser_.actions_left(b); });
}

void Client::fills_since(std::int64_t from_ms, Callback<std::vector<Fill>> cb) {
    if (need_universe<std::vector<Fill>>(cb, [=, this] { fills_since(from_ms, cb); }))
        return;
    fills_page(from_ms, {}, std::move(cb));
}

void Client::fills_page(std::int64_t from_ms, std::vector<Fill> got,
                        Callback<std::vector<Fill>> cb) {
    Action req = Action::parse(user_query("userFillsByTime"));
    req["startTime"] = from_ms;
    auto total = std::make_shared<std::size_t>(0);
    auto last_ms = std::make_shared<std::int64_t>(0);
    info<std::vector<Fill>>(
        req.dump(), 20,
        [this, from_ms, total, last_ms, got = std::move(got),
         cb = std::move(cb)](Result<std::vector<Fill>> r) mutable {
            if (!r.ok())
                return cb(std::move(r));
            throttle_.owe(static_cast<int>(*total / 20));
            got.insert(got.end(), r.value.begin(), r.value.end());
            if (*total < kFillsPerPage) {
                r.value = std::move(got);
                return cb(std::move(r));
            }
            // 满页说明后面还有。从最后一笔的时间接着要，重复的由上层按成交编号去掉
            if (*last_ms <= from_ms)
                return cb({Status::Unknown, {}, "同一毫秒的成交超过一页，翻不下去"});
            fills_page(*last_ms, std::move(got), std::move(cb));
        },
        [this, total, last_ms](std::string_view b) {
            auto fills = parser_.fills(b, universe_, *total, *last_ms);
            std::ranges::stable_sort(fills, {}, &Fill::time_ms);
            return fills;
        });
}

// 一步一步来，哪一步不对就停在哪一步。每一步返回空串是通过，否则是原因
struct Client::Steps : std::enable_shared_from_this<Steps> {
    Client& c;
    std::vector<std::string> coins;
    Callback<Nothing> cb;
    explicit Steps(Client& client) : c(client) {}

    template <class T>
    Callback<T> then(std::function<std::string(T&)> check, void (Steps::*next)()) {
        return [self = this->shared_from_this(), check, next](Result<T> r) {
            if (!r.ok())
                return self->cb({Status::Unknown, {}, "核对账户时查询失败：" + r.error});
            if (std::string why = check(r.value); !why.empty())
                return self->cb({Status::Refused, {}, std::move(why)});
            ((*self).*next)();
        };
    }
    void role(const evm::Address& who, std::function<std::string(Role&)> check,
              void (Steps::*next)()) {
        c.info<Role>(Action{{"type", "userRole"}, {"user", evm::to_hex(who.bytes)}}.dump(), 60,
                     then<Role>(std::move(check), next),
                     [&p = c.parser_](std::string_view b) { return p.role(b); });
    }
    static bool same(const std::string& text, const evm::Address& a) {
        return text == evm::to_hex(a.bytes); // 交易所给的都是小写
    }

    void agent() {
        const Account& a = *c.account_;
        role(
            a.api_key.address(),
            [&a](Role& r) -> std::string {
                if (r.role == "agent" && same(r.owner, a.master))
                    return {};
                return "API 钱包不是这个主账户授权的（交易所说它是 " + r.role.substr(0, 20) +
                       "）。主钱包自己的私钥不能放在这里";
            },
            &Steps::sub_account);
    }
    void sub_account() {
        const Account& a = *c.account_;
        if (!a.sub_account)
            return mode();
        role(
            *a.sub_account,
            [&a](Role& r) -> std::string {
                return r.role == "subAccount" && same(r.owner, a.master) ? ""
                                                                         : "子账户不属于这个主账户";
            },
            &Steps::mode);
    }
    void mode() {
        c.info<std::string>(c.user_query("userAbstraction"), 20,
                            then<std::string>(
                                [](std::string& m) -> std::string {
                                    // 统一账户里现货余额也算保证金，账户查询的数字含义不同
                                    return m == "disabled" || m == "default"
                                               ? ""
                                               : "账户是统一保证金模式（" + m.substr(0, 40) +
                                                     "），不支持";
                                },
                                &Steps::positions),
                            [&p = c.parser_](std::string_view b) { return p.text(b); });
    }
    // 有逐仓的持仓，人平掉就能好，所以当作没查成，过一会儿再来
    void positions() {
        c.account([next = then<AccountSnapshot>([](AccountSnapshot&) { return std::string(); },
                                                &Steps::leverage)](Result<AccountSnapshot> r) {
            if (std::string why = r.value.problem(); r.ok() && !why.empty())
                r = {Status::Unknown, {}, std::move(why)};
            next(std::move(r));
        });
    }
    void leverage() {
        if (coins.empty())
            return cb({Status::Ok, {}, {}});
        const std::string coin = coins.back();
        coins.pop_back();
        Action req = Action::parse(c.user_query("activeAssetData"));
        req["coin"] = coin;
        const std::int64_t want = c.account_->leverage;
        c.info<Leverage>(req.dump(), 20,
                         then<Leverage>(
                             [coin, want](Leverage& l) -> std::string {
                                 if (l.cross && l.value == want)
                                     return {};
                                 return coin + " 应当是全仓 " + std::to_string(want) +
                                        " 倍，交易所那边是" + (l.cross ? "全仓 " : "逐仓 ") +
                                        std::to_string(l.value) + " 倍";
                             },
                             &Steps::leverage),
                         [&p = c.parser_](std::string_view b) { return p.leverage(b); });
    }
};

void Client::verify(std::vector<std::string> coins, Callback<Nothing> cb) {
    auto steps = std::make_shared<Steps>(*this);
    steps->coins = std::move(coins);
    steps->cb = std::move(cb);
    load_universe(steps->then<Nothing>([](Nothing&) { return std::string(); }, &Steps::agent));
}

// ---- 交易 ----

void Client::place(std::vector<WireOrder> orders, std::int64_t expires_ms,
                   Callback<ExchangeReply> cb, std::function<bool()> before_send,
                   std::int64_t since_ns) {
    const std::size_t n = orders.size();
    auto check = [n, cb = std::move(cb)](Result<ExchangeReply> r) {
        // 答的张数和问的对不上，就不知道哪张是哪张
        if (r.ok() && r.value.statuses.size() != n)
            r = {Status::Unknown, {}, "下单的回答张数不对"};
        cb(std::move(r));
    };
    exchange(
        trade_, Throttle::Priority::Order, 1 + static_cast<int>(n / 40),
        [this, orders = std::move(orders), expires_ms](std::uint64_t nonce) {
            return signed_body(account_->api_key, mainnet_, order_action(orders), nonce,
                               account_->sub_account, expires_ms);
        },
        std::move(check), std::move(before_send), since_ns);
}

void Client::cancel(std::uint32_t asset, std::uint64_t cl_id, Callback<ExchangeReply> cb) {
    exchange(
        cancel_, Throttle::Priority::Cancel, 1,
        [this, asset, cl_id](std::uint64_t nonce) {
            return signed_body(account_->api_key, mainnet_, cancel_by_cloid_action(asset, cl_id),
                               nonce, account_->sub_account, {});
        },
        [cb = std::move(cb)](Result<ExchangeReply> r) {
            if (r.ok() && r.value.statuses.size() != 1)
                r = {Status::Unknown, {}, "撤单的回答张数不对"};
            cb(std::move(r));
        });
}

struct Client::CancelAll : std::enable_shared_from_this<CancelAll> {
    using Orders = std::vector<std::pair<std::uint32_t, std::uint64_t>>;
    Client& c;
    Callback<Nothing> cb;
    int left = 5;
    bool reloaded = false;
    std::string unknown{}; // 挂单里不在品种表的那个品种
    std::string why{};     // 最近一张没撤掉的原因
    CancelAll(Client& client, Callback<Nothing> done) : c(client), cb(std::move(done)) {}

    void list() {
        c.info<Orders>(
            c.user_query("openOrders"), 20,
            [self = shared_from_this()](Result<Orders> r) {
                if (!r.ok())
                    return self->cb({Status::Unknown, {}, "列挂单失败：" + r.error});
                self->cancel(std::move(r.value));
            },
            [self = shared_from_this()](std::string_view b) {
                self->unknown.clear();
                return self->c.parser_.open_orders(b, self->c.universe_, self->unknown);
            },
            Throttle::Priority::Cancel);
    }
    void cancel(Orders orders) {
        if (orders.empty() && unknown.empty())
            return cb({Status::Ok, {}, {}});
        if (orders.empty()) {
            // 剩下的都在不认识的品种上：还没拉过品种表，或者启动之后新上架的，重拉一次就有了
            if (std::exchange(reloaded, true))
                return cb({Status::Unknown, {}, unknown + " 不在品种表里，它的挂单撤不掉"});
            return c.load_universe([self = shared_from_this()](Result<Nothing> r) {
                if (!r.ok())
                    return self->cb({Status::Unknown, {}, "拉品种表失败：" + r.error});
                self->list();
            });
        }
        if (left-- == 0)
            return cb({Status::Unknown, {}, "撤了几遍还有挂单：" + why});
        const int weight = 1 + static_cast<int>(orders.size() / 40);
        c.exchange(
            c.cancel_, Throttle::Priority::Cancel, weight,
            [&c = c, orders = std::move(orders)](std::uint64_t nonce) {
                return signed_body(c.account_->api_key, c.mainnet_, cancel_action(orders), nonce,
                                   c.account_->sub_account, {});
            },
            [self = shared_from_this()](Result<ExchangeReply> r) {
                if (!r.ok())
                    return self->cb({r.status, {}, "撤单失败：" + r.error});
                // 单张撤不掉多半是刚好成交了，再列一遍就知道
                for (const auto& s : r.value.statuses)
                    if (s.kind == ExchangeReply::Status::Kind::Error)
                        self->why = s.error;
                self->list();
            });
    }
};

void Client::cancel_all(Callback<Nothing> cb) {
    std::make_shared<CancelAll>(*this, std::move(cb))->list();
}

void Client::schedule_cancel(std::optional<std::int64_t> time_ms, Callback<Nothing> cb) {
    // 走下单那条连接：定时全撤设好之后才放只挂单的单
    exchange(
        trade_, Throttle::Priority::Cancel, 1,
        [this, time_ms](std::uint64_t nonce) {
            return signed_body(account_->api_key, mainnet_, schedule_cancel_action(time_ms), nonce,
                               account_->sub_account, {});
        },
        [cb = std::move(cb)](Result<ExchangeReply> r) { cb({r.status, {}, std::move(r.error)}); });
}

struct Client::Flatten : std::enable_shared_from_this<Flatten> {
    using Book = std::pair<std::int64_t, std::int64_t>;
    Client& c;
    std::int64_t bps;
    Callback<std::size_t> cb;
    std::vector<Position> todo{};
    std::string errors{};
    Flatten(Client& client, std::int64_t b, Callback<std::size_t> done)
        : c(client), bps(b), cb(std::move(done)) {}

    void start(bool reloaded) {
        c.account([self = shared_from_this(), reloaded](Result<AccountSnapshot> r) {
            if (!r.ok())
                return self->cb({r.status, {}, "平仓前查持仓失败：" + r.error});
            if (r.value.positions.empty())
                return self->cb({Status::Ok, 0, {}});
            // 数量是 0 表示不在品种表里：可能是启动之后新上架的，重拉一次。拉不到就先平认识的
            if (!reloaded && std::ranges::count(r.value.positions, 0, &Position::qty) > 0)
                return self->c.load_universe([self](Result<Nothing>) { self->start(true); });
            self->todo = std::move(r.value.positions);
            self->next();
        });
    }
    void skip(const std::string& coin, const std::string& why) {
        errors += (errors.empty() ? "" : "；") + coin + " 没平：" + why;
        next();
    }
    // 查一个品种的盘口、马上下它的单，再轮到下一个：某个品种卡住时，前面的已经平了，
    // 后面的只多等它一次超时。价格也是刚查的。
    void next() {
        if (todo.empty())
            return finish();
        const Position p = std::move(todo.back());
        todo.pop_back();
        if (p.qty == 0)
            return skip(p.coin, p.problem);
        const Coin coin = c.universe_.at(p.coin);
        const int price_exp = kPerpPriceDecimals - coin.sz_decimals;
        c.info<Book>(
            Action{{"type", "l2Book"}, {"coin", p.coin}}.dump(), 2,
            [self = shared_from_this(), p, coin, price_exp](Result<Book> r) {
                if (!r.ok())
                    return self->skip(p.coin, "查盘口失败：" + r.error);
                const bool buy = p.qty < 0;
                const std::int64_t best = buy ? r.value.second : r.value.first;
                if (best == 0)
                    return self->skip(p.coin, "盘口上没有对手盘");
                self->send(p, coin, buy, best, price_exp);
            },
            [&parser = c.parser_, price_exp](std::string_view b) {
                return parser.top_of_book(b, price_exp);
            });
    }
    void send(const Position& p, const Coin& coin, bool buy, std::int64_t best, int price_exp) {
        const std::int64_t limit = core::mul_div_round(best, 10'000 + (buy ? bps : -bps), 10'000);
        // 往能成交的方向取整
        const std::int64_t tick = price_tick(std::max<std::int64_t>(limit, 1), price_exp);
        const std::int64_t price = buy ? core::ceil_to_step(limit, tick)
                                       : std::max(core::floor_to_step(limit, tick), tick);
        c.place({{.asset = coin.asset,
                  .buy = buy,
                  .price = wire_number(price, price_exp),
                  .size = wire_number(buy ? -p.qty : p.qty, coin.sz_decimals),
                  .reduce_only = true,
                  .ioc = true}},
                utc_now_ns() / 1'000'000 + 5'000,
                [self = shared_from_this(), name = p.coin](Result<ExchangeReply> r) {
                    if (!r.ok())
                        return self->skip(name, r.error);
                    if (const auto& s = r.value.statuses[0];
                        s.kind == ExchangeReply::Status::Kind::Error)
                        return self->skip(name, s.error);
                    self->next();
                });
    }
    void finish() {
        c.account([self = shared_from_this()](Result<AccountSnapshot> r) {
            if (!r.ok())
                self->errors +=
                    (self->errors.empty() ? "" : "；") + ("平仓后查持仓失败：" + r.error);
            self->cb({r.status, r.value.positions.size(), std::move(self->errors)});
        });
    }
};

void Client::flatten(std::int64_t slippage_bps, Callback<std::size_t> cb) {
    if (slippage_bps <= 0 || slippage_bps >= 10'000)
        throw std::invalid_argument("平仓的保护价要在 0 到 10000 个基点之间");
    std::make_shared<Flatten>(*this, slippage_bps, std::move(cb))->start(false);
}

} // namespace quant::venues::hyperliquid

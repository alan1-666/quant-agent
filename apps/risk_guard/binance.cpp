// 币安 U 本位永续。

#include "venue.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <map>

#include <nlohmann/json.hpp>

#include "quant/core/clock.hpp"
#include "quant/net/http_client.hpp"

namespace quant::guard {

namespace bn = venues::binance;
using core::kMoneyOne;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t kSec = 1'000'000'000;
constexpr int kExp = 8; // 没有品种表的客户端，价格和数量都按 8 位小数给

// 价格和数量过滤器里的步长，"0.010" → 小数位 2。
int decimals(const std::string& text) {
    const auto dot = text.find('.');
    const auto last = text.find_last_not_of('0');
    return dot == std::string::npos || last <= dot ? 0 : static_cast<int>(last - dot);
}

std::int64_t number(const std::string& text, int exp) {
    const auto v = core::parse_fixed(text, exp);
    if (!v || *v <= 0)
        throw std::runtime_error("币安的品种表里有看不懂的数 " + text);
    return *v;
}

// 请求客户端只收这样的品种代码。币安有中文名的品种，也有带下划线的交割合约。
bool plain(const std::string& symbol) {
    return std::ranges::all_of(symbol, [](unsigned char c) { return std::isalnum(c) != 0; });
}

struct Rule {
    core::Instrument in;
    std::int64_t max_qty{};    // 一张限价单最多这么多
    std::int64_t up{}, down{}; // 限价最多比标记价高、低这么多（10^-8），超过整张单被拒
};

// 品种表，和按它建的下单客户端。整份换掉，不就地改：正在平仓的那一轮拿着旧的那份走完。
struct Table {
    std::map<std::string, Rule> rules;
    std::map<std::string, std::string> bad; // 规则看不懂的品种和原因
    std::shared_ptr<bn::Client> client;     // 只用来下单、查单

    std::string unusable(const std::string& symbol) const {
        const auto it = bad.find(symbol);
        return it != bad.end() ? it->second : "不是 USDT 本位永续，或者不在币安的品种表里";
    }
};

class Binance final : public Venue {
public:
    Binance(asio::io_context& io, asio::ssl::context& tls, bn::Config config,
            std::set<std::string> symbols)
        : io_(io), tls_(tls), config_(std::move(config)), symbols_(std::move(symbols)),
          eyes_(connect({}, bn::Channel::Rest)) {}

    asio::awaitable<View> look() override {
        bn::Snapshot s = need(co_await wait_for<bn::Result<bn::Snapshot>>(
                                  [&](auto cb) { eyes_->snapshot(0, std::move(cb)); }),
                              "查账户");
        seen_ = std::move(s.positions);
        View v{.time_ns = eyes_->server_now_ns(), .equity = s.account.equity, .positions = {}};
        for (const bn::Position& p : seen_)
            v.positions.push_back({.symbol = p.symbol,
                                   .qty = core::format_fixed(p.position, kExp),
                                   .notional = p.notional < 0 ? -p.notional : p.notional});
        co_return v;
    }

    asio::awaitable<void> cancel_all(bool) override {
        halted_ = false;
        std::string why;
        for (int tries = 0;; ++tries) {
            const auto orders = need(co_await wait_for<bn::Result<std::vector<bn::OrderInfo>>>(
                                         [&](auto cb) { eyes_->open_orders(0, std::move(cb)); }),
                                     "列挂单");
            if (orders.empty())
                co_return;
            if (tries == 3)
                throw std::runtime_error("撤了三遍还有 " + std::to_string(orders.size()) +
                                         " 张挂单" + (why.empty() ? "" : "：" + why));
            why.clear();
            std::set<std::string> on; // 一个品种撤不掉，不耽误别的
            for (const bn::OrderInfo& o : orders)
                on.insert(o.symbol);
            for (const std::string& symbol : on) {
                if (!plain(symbol)) {
                    add_reason(why, symbol + " 的代码不是字母和数字，撤不了");
                    continue;
                }
                if (halted_)
                    co_return;
                const auto r = co_await wait_for<bn::Result<bn::None>>(
                    [&](auto cb) { eyes_->cancel_all(0, symbol, std::move(cb)); });
                if (r.outcome != bn::Outcome::Ok)
                    add_reason(why, symbol + " " + r.error);
            }
        }
    }

    asio::awaitable<Flattened> flatten(std::int64_t band) override {
        halted_ = false;
        if (!table_) { // 启动之后一直没拉到。一张单都还没发，拉不到就直接往外抛
            co_await load_table(closing_http_);
            (void)co_await look(); // 拉了一阵，持仓和标记价重新看
        }
        closing_ = table_; // 核对会换掉 table_，这一轮从头到尾用同一份
        Flattened out;
        bool unknown = false;
        std::vector<std::pair<std::uint32_t, std::uint64_t>> unclear;
        for (const bn::Position& p : seen_) {
            const auto rule = closing_->rules.find(p.symbol);
            if (rule == closing_->rules.end()) {
                unknown = true;
                add_reason(out.why, p.symbol + " 平不了：" + closing_->unusable(p.symbol));
                continue;
            }
            if (p.mark <= 0) {
                add_reason(out.why, p.symbol + " 没有标记价，定不了保护价");
                continue;
            }
            const core::OrderRequest o = close_order(rule->second, p, band);
            if (o.qty == 0) {
                add_reason(out.why, p.symbol + " 剩的不到一个最小单位，平不掉");
                continue;
            }
            if (halted_)
                break;
            const auto r = co_await place(o);
            if (r.outcome == bn::Outcome::Unknown)
                unclear.emplace_back(o.instrument_id, o.cl_id);
            if (r.outcome != bn::Outcome::Ok)
                add_reason(out.why, p.symbol + " " + r.error);
            else if (short_of(r.value))
                out.thin = true;
        }
        // 全部发完再来查不清楚的，免得一张卡住的单挡着别的品种
        for (const auto& [instrument, cl_id] : unclear)
            if (const auto end = co_await settle(instrument, cl_id))
                out.thin = out.thin || short_of(*end);
        if (unknown && !halted_) { // 也许是拉表之后才上架的。能平的都平了再去拉，下一次平它
            try {
                co_await load_table(closing_http_);
            } catch (const std::exception& e) {
                add_reason(out.why, e.what());
            }
        }
        co_return out;
    }

    void halt() override {
        halted_ = true;
        if (take_back_)
            take_back_();
    }

    asio::awaitable<void> check() override {
        co_await load_table(checking_http_);
        for (const std::string& s : symbols_)
            if (!table_->rules.contains(s))
                throw std::runtime_error("白名单里的 " + s + " 用不了：" + table_->unusable(s));
        checking_ = connect({}, bn::Channel::Rest);
        auto r = co_await wait_for<bn::Result<bn::Settings>>(
            [&](auto cb) { checking_->settings(0, std::move(cb)); });
        checking_.reset();
        const bn::Settings s = need(std::move(r), "查账户设置");
        if (!s.can_trade)
            throw std::runtime_error("这个 Key 不能交易");
        if (s.hedge_mode)
            throw std::runtime_error("账户是双向持仓，查不了也平不了");
    }

private:
    template <class T> static T need(bn::Result<T> r, const char* what) {
        if (r.outcome != bn::Outcome::Ok)
            throw std::runtime_error(std::string(what) + "没成功：" + r.error);
        return std::move(r.value);
    }

    std::shared_ptr<bn::Client> connect(std::vector<core::Instrument> instruments,
                                        bn::Channel channel) const {
        return std::make_shared<bn::Client>(
            io_, tls_,
            bn::ClientConfig{.rest = config_.rest,
                             .ws_api = config_.ws_api,
                             .channel = channel,
                             .instruments = std::move(instruments),
                             .accounts = {config_.accounts.at(0).credentials}});
    }

    // 品种的精度和规则直接问交易所，不用 refdata：平仓时要平的可能是表外的品种，
    // 而且不能因为一份旧文件里的步长不对，单子一直被拒。
    //
    // 一兆多，一分钟以内拉到过就不再拉。没拉到的一秒后就能再拉：没有它一张平仓单都发不出去。
    asio::awaitable<void> load_table(std::optional<net::HttpClient>& http) {
        if (core::mono_now_ns() < next_load_) {
            if (load_error_.empty())
                co_return;
            throw std::runtime_error(load_error_);
        }
        http.emplace(io_, tls_, config_.rest);
        const auto r = co_await wait_for<net::HttpResponse>([&](auto cb) {
            http->request({.target = "/fapi/v1/exchangeInfo", .timeout = 10s}, std::move(cb));
        });
        http.reset();
        std::int64_t pause = 1;
        try {
            if (r.outcome != net::Outcome::Ok || r.status != 200) {
                if (r.status == 429 || r.status == 418) // 被限频了还接着问，会被封得更久
                    pause = std::clamp<std::int64_t>(
                        core::parse_fixed(r.header("Retry-After"), 0).value_or(60), 1, 86'400);
                throw std::runtime_error(
                    r.outcome == net::Outcome::Ok ? "HTTP " + std::to_string(r.status) : r.error);
            }
            table_ = parse_table(r.body);
            load_error_.clear();
            pause = 60;
        } catch (const std::exception& e) {
            load_error_ = std::string("拉币安的品种表没成功：") + e.what();
        }
        next_load_ = core::mono_now_ns() + pause * kSec;
        if (!load_error_.empty())
            throw std::runtime_error(load_error_);
    }

    std::shared_ptr<const Table> parse_table(const std::string& body) const {
        auto fresh = std::make_shared<Table>();
        std::vector<core::Instrument> list;
        try {
            const json doc = json::parse(body);
            for (const json& s : doc.at("symbols")) {
                const std::string symbol = s.at("symbol");
                if (!symbol.ends_with("USDT") || !plain(symbol))
                    continue;
                try {
                    const Rule rule =
                        parse_rule(s, symbol, static_cast<std::uint32_t>(list.size()) + 1);
                    fresh->rules.emplace(symbol, rule);
                    list.push_back(rule.in);
                } catch (const std::exception& e) {
                    // 一个品种的规则看不懂，不能连累别的。要用到它时再报
                    fresh->bad[symbol] = e.what();
                }
            }
        } catch (const json::exception&) {
            throw std::runtime_error("内容看不懂");
        }
        if (list.empty())
            throw std::runtime_error("里面没有能用的 USDT 本位永续" +
                                     (fresh->bad.empty() ? ""
                                                         : "，例如 " + fresh->bad.begin()->first +
                                                               "：" + fresh->bad.begin()->second));
        // 没有变化就接着用原来的连接
        const bool same =
            table_ &&
            std::ranges::equal(fresh->rules, table_->rules, [](const auto& a, const auto& b) {
                const core::Instrument &x = a.second.in, &y = b.second.in;
                return a.first == b.first && x.id == y.id && x.tick == y.tick && x.lot == y.lot &&
                       x.price_exp == y.price_exp && x.qty_exp == y.qty_exp;
            });
        fresh->client = same ? table_->client : connect(std::move(list), config_.channel);
        return fresh;
    }

    static Rule parse_rule(const json& s, const std::string& symbol, std::uint32_t id) {
        Rule r{.in = {.id = id, .venue = "binance_um", .symbol = symbol, .kind = core::Kind::Perp}};
        for (const json& f : s.at("filters")) {
            const std::string type = f.at("filterType");
            if (type == "PRICE_FILTER") {
                const std::string tick = f.at("tickSize");
                r.in.price_exp = decimals(tick);
                r.in.tick = number(tick, r.in.price_exp);
            } else if (type == "LOT_SIZE") {
                const std::string step = f.at("stepSize");
                r.in.qty_exp = decimals(step);
                r.in.lot = number(step, r.in.qty_exp);
                r.max_qty = core::trunc_to_step(number(f.at("maxQty"), r.in.qty_exp), r.in.lot);
            } else if (type == "PERCENT_PRICE") {
                r.up = number(f.at("multiplierUp"), core::kMoneyExp) - kMoneyOne;
                r.down = kMoneyOne - number(f.at("multiplierDown"), core::kMoneyExp);
            }
        }
        core::validate(r.in); // 两个精度都不超过 8 位，也在这里验
        if (r.max_qty <= 0 || r.up <= 0 || r.down <= 0)
            throw std::runtime_error("币安的品种表缺 " + symbol + " 的规则");
        return r;
    }

    // 持仓和标记价是 8 位小数的，这里换成这个品种的精度。
    static core::OrderRequest close_order(const Rule& r, const bn::Position& p, std::int64_t band) {
        const bool buy = p.position < 0;
        // 留一成余量：标记价从查到到下单之间还在动，贴着上限会被拒
        band = std::min(band, (buy ? r.up : r.down) / 10 * 9);
        const std::int64_t limit =
            core::mul_div_round(p.mark, buy ? kMoneyOne + band : kMoneyOne - band, kMoneyOne);
        const std::int64_t price_unit = core::pow10(kExp - r.in.price_exp),
                           qty_unit = core::pow10(kExp - r.in.qty_exp),
                           tick = r.in.tick * price_unit, lot = r.in.lot * qty_unit;
        const std::int64_t price = buy ? core::ceil_to_step(limit, tick)
                                       : std::max(core::floor_to_step(limit, tick), tick);
        const std::int64_t qty = core::trunc_to_step(buy ? -p.position : p.position, lot);
        return {.cl_id = next_order_id(),
                .instrument_id = r.in.id,
                .side = buy ? core::Side::Buy : core::Side::Sell,
                .kind = core::OrderKind::Ioc,
                .price = price / price_unit,
                // 超过一张单的上限，剩下的下一次再平
                .qty = std::min(qty / qty_unit, r.max_qty),
                .reduce_only = true};
    }
    static bool short_of(const bn::OrderInfo& o) { return o.executed < o.qty; }

    // 发一张单。等着的时候人解锁了，还在本地排队（限频、等对时）的就拿回来，不发了。
    asio::awaitable<bn::Result<bn::OrderInfo>> place(core::OrderRequest o) {
        auto r = co_await wait_for<bn::Result<bn::OrderInfo>>([&](auto cb) {
            take_back_ = [this, id = o.cl_id, cb] {
                if (closing_->client->withdraw(0, id))
                    cb({.outcome = bn::Outcome::NotSent, .error = "已经解锁，没有发出去"});
            };
            closing_->client->place(0, o, cb);
        });
        take_back_ = nullptr;
        co_return r;
    }

    // 不知道执行没有的单，等到有结论为止，绝不重发。查到它结束了就是结论。
    // 查不到也有结论：请求带着有效期，过了期币安就不受理，所以那之后它要么已经成交、
    // 要么永远不会成交，再看一次持仓就是准的。这时返回空。
    asio::awaitable<std::optional<bn::OrderInfo>> settle(std::uint32_t instrument,
                                                         std::uint64_t cl_id) {
        const std::int64_t gone =
            core::mono_now_ns() + std::chrono::nanoseconds(bn::kRecvWindow + 1s).count();
        while (core::mono_now_ns() < gone) {
            const auto r = co_await wait_for<bn::Result<bn::OrderInfo>>(
                [&](auto cb) { closing_->client->query(0, instrument, cl_id, std::move(cb)); });
            if (r.outcome == bn::Outcome::Ok && r.value.state != bn::OrderInfo::State::Open)
                co_return r.value;
            co_await sleep_for(500ms);
        }
        co_return std::nullopt;
    }

    asio::io_context& io_;
    asio::ssl::context& tls_;
    bn::Config config_;
    std::set<std::string> symbols_;
    // 看账户、列挂单、撤单都不给品种表：有了表，它就按现在的步长去解析，只要有一张单、一个持仓
    // 比步长更细（交易所调过步长），整份都会解析失败，一张也撤不掉、一个也看不见。
    std::shared_ptr<bn::Client> eyes_;
    std::shared_ptr<const Table> table_;
    std::vector<bn::Position> seen_;
    // 平仓、核对各用各的，哪边卡住了都不挡着另一边。都放在成员里，不放在协程里：
    // 客户端拿着回调，回调拿着协程，协程再拿着客户端，三个就谁也放不掉了。
    std::shared_ptr<const Table> closing_;
    std::shared_ptr<bn::Client> checking_;
    std::optional<net::HttpClient> closing_http_, checking_http_;
    std::int64_t next_load_ = 0;
    std::string load_error_;
    bool halted_ = false;
    std::function<void()> take_back_; // 拿回正在等的那张平仓单
};

} // namespace

std::unique_ptr<Venue> make_binance(asio::io_context& io, asio::ssl::context& tls,
                                    bn::Config config, std::set<std::string> symbols) {
    return std::make_unique<Binance>(io, tls, std::move(config), std::move(symbols));
}

} // namespace quant::guard

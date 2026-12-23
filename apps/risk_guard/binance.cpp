// 币安 U 本位永续。

#include "venue.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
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

class Binance final : public Venue {
public:
    Binance(asio::io_context& io, asio::ssl::context& tls, bn::Config config,
            std::set<std::string> symbols)
        : io_(io), tls_(tls), config_(std::move(config)), symbols_(std::move(symbols)),
          http_(io, tls, config_.rest) {
        connect({});
    }

    asio::awaitable<View> look() override {
        bn::Snapshot s = need(co_await wait_for<bn::Result<bn::Snapshot>>(
                                  [&](auto cb) { client_->snapshot(0, std::move(cb)); }),
                              "查账户");
        seen_ = std::move(s.positions);
        View v{.time_ns = client_->server_now_ns(), .equity = s.account.equity, .positions = {}};
        for (const bn::Position& p : seen_) {
            const auto in = instruments_.find(p.symbol);
            const int exp = p.instrument_id != 0 ? in->second.in.qty_exp : 8;
            v.positions.push_back({.symbol = p.symbol,
                                   .qty = core::format_fixed(p.position, exp),
                                   .notional = p.notional < 0 ? -p.notional : p.notional});
        }
        co_return v;
    }

    asio::awaitable<void> cancel_all() override {
        std::string why;
        for (int tries = 0;; ++tries) {
            const auto orders = need(co_await wait_for<bn::Result<std::vector<bn::OrderInfo>>>(
                                         [&](auto cb) { client_->open_orders(0, std::move(cb)); }),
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
                const auto r = co_await wait_for<bn::Result<bn::None>>(
                    [&](auto cb) { client_->cancel_all(0, symbol, std::move(cb)); });
                if (r.outcome != bn::Outcome::Ok)
                    add_reason(why, symbol + " " + r.error);
            }
        }
    }

    asio::awaitable<std::string> flatten(std::int64_t band) override {
        std::string problems;
        if (std::ranges::count(seen_, 0U, &bn::Position::instrument_id) > 0 &&
            core::mono_now_ns() >= next_load_) {
            // 启动时没拉到品种表，或者之后才上架的。拉不到就先平认识的
            bool loaded = false;
            try {
                co_await load_instruments();
                loaded = true;
            } catch (const std::exception& e) {
                add_reason(problems, e.what());
            }
            if (loaded) // 精度可能变了，原来的持仓数不能再用。这次查不到就不下单，往外抛
                (void)co_await look();
        }
        std::vector<std::pair<std::uint32_t, std::uint64_t>> unclear;
        for (const bn::Position& p : std::vector(seen_)) {
            if (p.instrument_id == 0) {
                add_reason(problems, p.symbol + " 平不了：" + unusable(p.symbol));
                continue;
            }
            if (p.mark <= 0) {
                add_reason(problems, p.symbol + " 没有标记价，定不了保护价");
                continue;
            }
            const core::OrderRequest o = close_order(p, band);
            const auto r = co_await wait_for<bn::Result<bn::OrderInfo>>(
                [&](auto cb) { client_->place(0, o, std::move(cb)); });
            if (r.outcome == bn::Outcome::Unknown)
                unclear.emplace_back(o.instrument_id, o.cl_id);
            if (r.outcome != bn::Outcome::Ok)
                add_reason(problems, p.symbol + " " + r.error);
            else if (r.value.executed < o.qty)
                add_reason(problems, p.symbol + " 没有全部成交");
        }
        // 全部发完再来查不清楚的，免得一张卡住的单挡着别的品种
        for (const auto& [instrument, cl_id] : unclear)
            co_await settle(instrument, cl_id);
        co_return problems;
    }

    asio::awaitable<void> check() override {
        co_await load_instruments();
        for (const std::string& s : symbols_)
            if (!instruments_.contains(s))
                throw std::runtime_error("白名单里的 " + s + " 用不了：" + unusable(s));
        const bn::Settings s = need(co_await wait_for<bn::Result<bn::Settings>>(
                                        [&](auto cb) { client_->settings(0, std::move(cb)); }),
                                    "查账户设置");
        if (!s.can_trade)
            throw std::runtime_error("这个 Key 不能交易");
        if (s.hedge_mode)
            throw std::runtime_error("账户是双向持仓，查不了也平不了");
    }

private:
    struct Rule {
        core::Instrument in;
        std::int64_t max_qty{};    // 一张限价单最多这么多
        std::int64_t up{}, down{}; // 限价最多比标记价高、低这么多（10^-8），超过整张单被拒
    };

    template <class T> static T need(bn::Result<T> r, const char* what) {
        if (r.outcome != bn::Outcome::Ok)
            throw std::runtime_error(std::string(what) + "没成功：" + r.error);
        return std::move(r.value);
    }

    std::string unusable(const std::string& symbol) const {
        const auto it = bad_.find(symbol);
        return it != bad_.end() ? it->second : "不是 USDT 本位永续，或者不在币安的品种表里";
    }

    void connect(std::vector<core::Instrument> instruments) {
        client_ = std::make_unique<bn::Client>(
            io_, tls_,
            bn::ClientConfig{.rest = config_.rest,
                             .ws_api = config_.ws_api,
                             .channel = config_.channel,
                             .instruments = std::move(instruments),
                             .accounts = {config_.accounts.at(0).credentials}});
    }

    // 品种的精度和规则直接问交易所，不用 refdata：平仓时要平的可能是表外的品种，
    // 而且不能因为一份旧文件里的步长不对，单子一直被拒。
    asio::awaitable<void> load_instruments() {
        next_load_ = core::mono_now_ns() + 60'000'000'000; // 一兆多，平不掉的品种别每次都拉
        const auto r = co_await wait_for<net::HttpResponse>([&](auto cb) {
            http_.request({.target = "/fapi/v1/exchangeInfo", .timeout = 20s}, std::move(cb));
        });
        if (r.outcome != net::Outcome::Ok || r.status != 200)
            throw std::runtime_error(
                "拉币安的品种表没成功：" +
                (r.outcome == net::Outcome::Ok ? "HTTP " + std::to_string(r.status) : r.error));
        std::map<std::string, Rule> fresh;
        std::map<std::string, std::string> bad;
        std::vector<core::Instrument> list;
        try {
            const json doc = json::parse(r.body);
            for (const json& s : doc.at("symbols")) {
                const std::string symbol = s.at("symbol");
                if (!symbol.ends_with("USDT") || !plain(symbol))
                    continue;
                try {
                    const Rule rule =
                        parse_rule(s, symbol, static_cast<std::uint32_t>(list.size()) + 1);
                    fresh.emplace(symbol, rule);
                    list.push_back(rule.in);
                } catch (const std::exception& e) {
                    // 一个品种的规则看不懂，不能连累别的。要用到它时再报
                    bad[symbol] = e.what();
                }
            }
        } catch (const json::exception&) {
            throw std::runtime_error("币安的品种表看不懂");
        }
        if (list.empty())
            throw std::runtime_error(
                "币安的品种表里没有能用的 USDT 本位永续" +
                (bad.empty() ? "" : "，例如 " + bad.begin()->first + "：" + bad.begin()->second));
        // 换表不换进程：没有变化就接着用原来的连接
        const bool same = std::ranges::equal(fresh, instruments_, [](const auto& a, const auto& b) {
            const core::Instrument &x = a.second.in, &y = b.second.in;
            return a.first == b.first && x.id == y.id && x.tick == y.tick && x.lot == y.lot &&
                   x.price_exp == y.price_exp && x.qty_exp == y.qty_exp;
        });
        instruments_ = std::move(fresh);
        bad_ = std::move(bad);
        if (!same)
            connect(std::move(list));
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
        core::validate(r.in);
        if (r.max_qty <= 0 || r.up <= 0 || r.down <= 0)
            throw std::runtime_error("币安的品种表缺 " + symbol + " 的规则");
        return r;
    }

    core::OrderRequest close_order(const bn::Position& p, std::int64_t band) const {
        const Rule& r = instruments_.at(p.symbol);
        const bool buy = p.position < 0;
        // 留一成余量：标记价从查到到下单之间还在动，贴着上限会被拒
        band = std::min(band, (buy ? r.up : r.down) / 10 * 9);
        const std::int64_t limit =
            core::mul_div_round(p.mark, buy ? kMoneyOne + band : kMoneyOne - band, kMoneyOne);
        return {.cl_id = next_order_id(),
                .instrument_id = r.in.id,
                .side = buy ? core::Side::Buy : core::Side::Sell,
                .kind = core::OrderKind::Ioc,
                .price = buy ? core::ceil_to_step(limit, r.in.tick)
                             : std::max(core::floor_to_step(limit, r.in.tick), r.in.tick),
                // 超过一张单的上限，剩下的下一次再平
                .qty = std::min(buy ? -p.position : p.position, r.max_qty),
                .reduce_only = true};
    }

    // 不知道执行没有的单，等到有结论为止，绝不重发。查到它结束了就是结论。
    // 查不到也有结论：请求带着有效期，过了期币安就不受理，所以那之后它要么已经成交、
    // 要么永远不会成交，再看一次持仓就是准的。
    asio::awaitable<void> settle(std::uint32_t instrument, std::uint64_t cl_id) {
        const std::int64_t gone =
            core::mono_now_ns() + std::chrono::nanoseconds(bn::kRecvWindow + 1s).count();
        while (core::mono_now_ns() < gone) {
            const auto r = co_await wait_for<bn::Result<bn::OrderInfo>>(
                [&](auto cb) { client_->query(0, instrument, cl_id, std::move(cb)); });
            if (r.outcome == bn::Outcome::Ok && r.value.state != bn::OrderInfo::State::Open)
                co_return;
            co_await sleep_for(500ms);
        }
    }

    asio::io_context& io_;
    asio::ssl::context& tls_;
    bn::Config config_;
    std::set<std::string> symbols_;
    net::HttpClient http_;
    std::map<std::string, Rule> instruments_;
    std::map<std::string, std::string> bad_; // 规则看不懂的品种和原因
    std::unique_ptr<bn::Client> client_;
    std::vector<bn::Position> seen_;
    std::int64_t next_load_ = 0;
};

} // namespace

std::unique_ptr<Venue> make_binance(asio::io_context& io, asio::ssl::context& tls,
                                    bn::Config config, std::set<std::string> symbols) {
    return std::make_unique<Binance>(io, tls, std::move(config), std::move(symbols));
}

} // namespace quant::guard

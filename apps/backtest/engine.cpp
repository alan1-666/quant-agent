#include "engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "quant/core/colfile.hpp"
#include "quant/core/refdata.hpp"
#include "quant/sim/sim.hpp"
#include "quant/wasm/input_log.hpp"
#include "strategy_host.hpp"

namespace quant::backtest {

using namespace core;

namespace {

constexpr std::int64_t kMinuteNs = 60'000'000'000;
// 成员会变时，数据断开超过这么久就算下线：选币每半年一次，掉出名单的那段没有数据。
constexpr std::int64_t kOfflineNs = kDayNs;

struct Feed {
    Instrument info;
    std::optional<Dataset> bars, funding; // 资金费只有永续有
    std::span<const std::int64_t> t, o, h, l, c, ft, fr,
        fp,                               // f 开头的是资金费：结算时间、费率、价格
        special;                          // 1 是分红的结算。结过分红的品种才有这一列
    std::span<const double> v, liquidity; // 流动性和 gas 价只有池子有
    std::span<const std::int64_t> gas;
    std::size_t next = 0, end = 0; // 下一根还没用的行；用到哪一行为止
    std::int64_t close = 0;        // 最近一根的收盘价，0 表示还没有
    bool present = false;          // 当前这一分钟有没有数据
    bool online = false;           // 上线了，还没下线
    std::size_t next_funding = 0;
    std::int64_t last_rate = 0;
    std::int64_t traded = 0;                               // 最近一根有成交的线，它的开始时刻
    std::vector<std::pair<std::size_t, std::int64_t>> due; // 还没入账的分红：第几行、当时的持仓

    // absent：没有这个目录。该不该有，等知道了从哪天跑起再查。
    Feed(Instrument i, const std::filesystem::path& dir, bool absent) : info(std::move(i)) {
        if (absent)
            return;
        bars.emplace(dir / "bars");
        t = bars->i64("open_time_ns");
        o = bars->i64("open");
        h = bars->i64("high");
        l = bars->i64("low");
        c = bars->i64("close");
        v = bars->f64("volume");
        if (info.kind == Kind::Perp) {
            funding.emplace(dir / "funding");
            ft = funding->i64("funding_time_ns");
            fr = funding->i64("rate");
            fp = funding->i64("price");
            if (funding->has("special"))
                special = funding->i64("special");
        } else {
            liquidity = bars->f64("liquidity");
            gas = bars->i64("gas_price_wei");
        }
    }
};

double usd(Money m) {
    return static_cast<double>(m) / static_cast<double>(kMoneyOne);
}

// 除息前半小时交易所只收减仓的单。从除息那一刻起，到有了除息后的第一笔成交为止，什么都不发：这时
// 最近的成交价还是除息前的，按它平多等于白拿一次分红，按它平空等于白赔一次，都是假的。
oms::Gate gate_of(const Feed& f, std::int64_t now) {
    for (const auto& a : f.info.actions)
        if (a.kind == CorpAction::Kind::Dividend && a.effective_ns <= now &&
            f.traded < a.effective_ns)
            return oms::Gate::Closed;
    return f.info.reduce_only_at(now) ? oms::Gate::ReduceOnly : oms::Gate::Open;
}

std::string utc_day(std::int64_t ns) {
    using namespace std::chrono;
    const year_month_day d{floor<days>(sys_time<nanoseconds>{nanoseconds{ns}})};
    char s[16];
    std::snprintf(s, sizeof s, "%04d-%02u-%02u", static_cast<int>(d.year()),
                  static_cast<unsigned>(d.month()), static_cast<unsigned>(d.day()));
    return s;
}

} // namespace

Result run(const Params& p) {
    std::ifstream in(p.strategy, std::ios::binary);
    if (!in)
        throw std::runtime_error("打不开策略模块 " + p.strategy.string());
    std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
    // 策略声明的每个品种都要有品种信息和数据。只有要跑的这段时间一直不在名单里的可以没有数据
    auto refdata = load_refdata(p.refdata.string());
    StrategyHost strategy(bytes, refdata);
    std::optional<wasm::InputLogWriter> input_log;
    if (!p.input_log.empty())
        strategy.set_input_log(&input_log.emplace(p.input_log, 0, bytes));

    const std::vector<Instrument>& instruments = strategy.instruments();
    std::vector<Feed> feeds;
    for (const auto& i : instruments) {
        const auto dir = p.data / i.venue / i.symbol;
        feeds.emplace_back(
            i, dir, strategy.spec().rolling && !i.members.empty() && !std::filesystem::exists(dir));
    }
    const bool pool = strategy.spot();
    if (pool && p.leverage_bp > 10'000)
        throw std::invalid_argument("现货没有杠杆，--leverage 不能大于 1");

    bool rolling = strategy.spec().rolling;

    // 成员固定：只跑所有品种都已上市、都还有数据的那一段。
    // 成员会变：从第一个品种上线跑到最后一个下线。中间缺的分钟都在主循环里处理。
    auto row = [](std::span<const std::int64_t> t, std::int64_t at) {
        return static_cast<std::size_t>(std::lower_bound(t.begin(), t.end(), at) - t.begin());
    };
    std::int64_t start = rolling ? INT64_MAX : p.from_ns, stop = rolling ? 0 : p.to_ns;
    for (const auto& f : feeds) {
        std::size_t first = row(f.t, p.from_ns), end = row(f.t, p.to_ns);
        if (first >= end && rolling)
            continue; // 这段时间它不在名单里
        if (first >= end)
            throw wasm::StrategyError(f.info.symbol + "：指定的时间范围内没有数据");
        std::int64_t from = f.t[first], to = f.t[end - 1] + kMinuteNs;
        start = rolling ? std::min(start, from) : std::max(start, from);
        stop = rolling ? std::max(stop, to) : std::min(stop, to);
    }
    // 不按 --from 查：门 5 的 --from 总是 2020 年，行情却只取了最近几周，实际从有行情的那天跑起
    for (const auto& f : feeds)
        if (!f.bars &&
            strategy.next_listed(f.info, start == INT64_MAX ? p.from_ns : start) < p.to_ns)
            throw std::runtime_error((p.data / f.info.venue / f.info.symbol).string() +
                                     "：没有这个目录，可是这段时间它在名单里");
    if (start >= stop)
        throw wasm::StrategyError("这几个品种没有共同的时间段");
    for (const auto& f : feeds) {
        // 漏一次分红，账上就多亏一次；漏一次拆股，就是一分钟亏掉八成。宁可不跑
        if (f.info.market.empty() || stop <= f.info.actions_until_ns)
            continue;
        const std::string until = f.info.actions_until_ns
                                      ? "只查到 " + utc_day(f.info.actions_until_ns)
                                      : "还没有（refdata.json 旁边没有 corp_actions.json）";
        throw std::runtime_error(f.info.symbol + "：分红和拆股" + until + "，行情到 " +
                                 utc_day(stop) + "。先跑 research.events.sources 和 " +
                                 "research.events.actions，或者把 --to 往前调");
    }
    for (auto& f : feeds) {
        f.next = row(f.t, start);
        f.end = row(f.t, stop);
        f.next_funding = row(f.ft, start);
    }

    sim::Sim sim(
        instruments,
        {.initial_cash = p.capital, .fee_mult_bp = p.fee_mult_bp, .slip_mult_bp = p.slip_mult_bp});

    // 回测用的风控限额：以「资金 × 杠杆」为基准留出余量，只防明显的错单。实盘的限额在配置里单独定。
    Money budget = mul_div_round(p.capital, p.leverage_bp, 10'000);
    oms::Config cfg;
    cfg.start_sec = 1;
    cfg.capital = p.capital;
    cfg.leverage_bp = p.leverage_bp;
    cfg.rebalance_threshold = p.capital / 200; // 资金的 0.5%
    cfg.algo = p.algo;
    for (const auto& i : instruments)
        cfg.limits.instruments[i.id] = {.max_order_notional = 2 * budget,
                                        .max_order_qty = INT64_MAX,
                                        .max_position_notional = 2 * budget};
    cfg.limits.price_band = 5'000'000; // 5%
    cfg.limits.strategy_max_gross = cfg.limits.account_max_gross = 2 * budget;
    cfg.limits.max_leverage_bp = 3 * p.leverage_bp;
    cfg.limits.strategy_orders_per_window = cfg.limits.venue_orders_per_window = 100;
    cfg.limits.stale_after_ns = 5 * kMinuteNs;
    cfg.limits.max_consecutive_rejects = 10;
    oms::Oms oms(instruments, cfg);

    Result r;
    r.initial = p.capital;
    for (const auto& i : instruments) {
        if (i.market.empty())
            continue;
        CorpCount& n = r.corp_actions[i.symbol];
        for (const auto& a : i.actions)
            if (start <= a.effective_ns && a.effective_ns < stop)
                ++(a.kind == CorpAction::Kind::Split ? n.splits : n.dividends);
    }
    std::vector<oms::Command> cmds;
    std::vector<ExecReport> reports;
    std::map<std::uint32_t, double> standing; // 每个品种当前生效的目标

    auto record_fill = [&](const ExecReport& e) {
        const Instrument& info = std::find_if(feeds.begin(), feeds.end(), [&](const Feed& f) {
                                     return f.info.id == e.instrument_id;
                                 })->info;
        r.traded_notional += notional(e.fill_price, info.price_exp, e.fill_qty, info.qty_exp);
        ++(e.is_maker ? r.maker_fills : r.taker_fills);
        r.fills.push_back(
            {e.ts_ns, e.instrument_id, e.side, e.is_maker, e.fill_price, e.fill_qty, e.fee});
    };
    // 目标只在变化时记一条
    auto record_target = [&](std::int64_t now, std::uint32_t id, double weight) {
        if (auto [last, first] = standing.try_emplace(id, weight);
            first || last->second != weight) {
            last->second = weight;
            r.targets.push_back({now, id, weight});
        }
    };

    // 强制平掉一个品种剩下的持仓，挂单一起作废。价格是它最近的收盘价加滑点。返回平了几次。
    auto close_out = [&](std::uint32_t id, std::int64_t at) {
        sim.close_out(id, at, reports);
        oms.on_closed_out(id);
        const auto fills = std::exchange(reports, {});
        for (const auto& e : fills)
            record_fill(e);
        record_target(at, id, 0.0);
        return fills.size();
    };

    // 把订单管理的命令交给成交模型，把回报送回去，直到两边都没有新东西。
    auto settle = [&](std::int64_t now) {
        while (!cmds.empty() || !reports.empty()) {
            for (const auto& c : std::exchange(cmds, {})) {
                if (c.kind == oms::Command::Kind::New)
                    sim.submit(c.order, now, reports);
                else if (c.kind == oms::Command::Kind::Cancel)
                    sim.cancel(c.order.cl_id, now, reports);
                else
                    throw std::logic_error("回测里不该出现查单：成交模型的回报是立刻给的");
            }
            for (const auto& e : std::exchange(reports, {})) {
                if (e.status == OrderStatus::Filled || e.status == OrderStatus::PartiallyFilled)
                    record_fill(e);
                oms.on_report(e, now, cmds);
            }
        }
    };

    auto minutes = static_cast<std::size_t>((stop - start) / kMinuteNs);
    for (const auto& f : feeds) {
        std::size_t missing = rolling ? 0 : minutes - (f.end - f.next);
        if (rolling) // 不在名单里的那几段不算缺，只数在线时的洞
            for (std::size_t i = f.next + 1; i < f.end; ++i)
                if (std::int64_t gap = f.t[i] - f.t[i - 1]; gap <= kOfflineNs)
                    missing += static_cast<std::size_t>(gap / kMinuteNs - 1);
        if (missing)
            r.missing_minutes[f.info.symbol] = missing;
    }
    r.times_ns.reserve(minutes);
    r.equity.reserve(minutes);
    std::int64_t previous = start - 1; // 上一根的开始时刻
    for (;;) {
        // 下一个有数据的分钟。某个品种这一分钟没有数据，就当它停牌：
        // 不撮合、不喂给策略，订单留着，权益按最近的收盘价算。
        std::int64_t open_time = INT64_MAX;
        for (const auto& f : feeds)
            if (f.next < f.end)
                open_time = std::min(open_time, f.t[f.next]);
        if (open_time == INT64_MAX)
            break;
        std::int64_t now = open_time + kMinuteNs; // 这一分钟收盘的时刻

        // 股票合约：拆股停盘时策略早就空仓了，还剩的零头按停盘前的价格平掉，不换算成新的股数
        for (const auto& i : instruments)
            for (const auto& a : i.actions)
                if (a.kind == CorpAction::Kind::Split && previous < a.effective_ns &&
                    a.effective_ns <= open_time)
                    r.corp_actions[i.symbol].close_outs += close_out(i.id, open_time);
        previous = open_time;

        // 1. 这根 K 线撮合上一分钟留下的订单
        for (auto& f : feeds) {
            f.present = f.next < f.end && f.t[f.next] == open_time;
            if (!f.present)
                continue;
            std::size_t i = f.next++;
            sim::Bar bar{f.t[i], f.o[i], f.h[i], f.l[i], f.c[i]};
            if (pool) {
                // 成交模型用上一分钟收盘的状态成交，靠的就是这个性质
                if (f.close != 0 && f.o[i] != f.close)
                    throw std::runtime_error(f.info.symbol + "：池子的开盘价不等于上一分钟收盘价");
                bar.liquidity = f.liquidity[i];
                bar.gas_price_wei = f.gas[i];
            }
            f.close = f.c[i];
            f.online = true;
            if (f.v[i] > 0)
                f.traded = open_time;
            sim.on_bar(f.info.id, bar, reports);
        }
        for (const auto& f : feeds)
            if (!f.info.actions.empty())
                oms.set_gate(f.info.id, gate_of(f, now));
        settle(now);

        // 2. 资金费：结算时刻落在这一分钟的结束（含）之前的，都在这里结
        for (auto& f : feeds) {
            for (; f.next_funding < f.ft.size() && f.ft[f.next_funding] <= now; ++f.next_funding) {
                const std::size_t k = f.next_funding;
                if (!f.special.empty() && f.special[k] != 0) {
                    f.due.emplace_back(k, sim.position(f.info.id));
                    continue;
                }
                f.last_rate = f.fr[k];
                sim.on_funding(f.info.id, f.last_rate, f.fp[k]);
            }
            // 分红也走资金费结算，钱是真的，但它不是费率，不给策略看。金额按结算那一刻的持仓算，
            // 等结算以后第一笔成交的那一根才入账：在那之前最近的成交价还是除息前的，先入账的话
            // 权益会凭空高出一截再掉回来，回撤和日收益都跟着错
            if (f.due.empty() || f.traded != open_time)
                continue;
            CorpCount& n = r.corp_actions[f.info.symbol];
            std::erase_if(f.due, [&](const auto& due) {
                const auto [k, position] = due;
                if (f.ft[k] == now)
                    return false;
                n.cash -= sim.on_funding(f.info.id, f.fr[k], f.fp[k], position);
                ++n.settled;
                return true;
            });
        }

        // 成员会变时，这是它下线前的最后一根：持仓强制平掉。一直到回测结束都有数据的不算下线。
        if (rolling)
            for (auto& f : feeds) {
                std::int64_t next = f.next < f.t.size() ? f.t[f.next] : INT64_MAX;
                if (!f.present || now >= stop || next - open_time <= kOfflineNs)
                    continue;
                f.online = false;
                r.close_outs += close_out(f.info.id, now);
            }

        // 3. 行情和权益交给订单管理
        for (const auto& f : feeds) {
            if (!f.present || !f.online)
                continue;
            auto q = sim.bbo(f.info.id);
            oms.on_market(f.info.id, q.bid, q.ask, f.close, now);
        }
        oms.on_equity(sim.equity());

        // 4. 策略看到这根已收盘的线，给出目标
        strategy.begin(open_time);
        for (std::size_t k = 0; k < feeds.size(); ++k) {
            const Feed& f = feeds[k];
            if (!f.present)
                continue;
            std::size_t i = f.next - 1;
            strategy.add(k, {f.o[i], f.h[i], f.l[i], f.c[i], f.v[i], f.last_rate,
                             oms.position_weight(f.info.id)});
        }
        auto online = [&](std::uint32_t id) { // 刚下线，或者还没上线：目标不生效
            return std::find_if(feeds.begin(), feeds.end(),
                                [&](const Feed& f) { return f.info.id == id; })
                ->online;
        };
        for (const auto& target : strategy.run(now, false, online, now >= stop)) {
            record_target(now, target.instrument_id, target.weight);
            oms.on_target(target.instrument_id, target.weight, now, cmds);
        }
        oms.on_timer(now, cmds);
        settle(now);

        r.times_ns.push_back(now);
        r.equity.push_back(sim.equity());
    }

    r.first_ns = start;
    r.bars = r.times_ns.size();
    r.last_ns = r.times_ns.back();
    r.final_equity = r.equity.back();
    r.fees = sim.fees_paid();
    r.funding = sim.funding_paid();
    r.orders = oms.counters().orders;
    r.risk_rejects = oms.counters().risk_rejects;
    r.venue_rejects = oms.counters().venue_rejects;
    r.pool = pool;
    r.rolling = rolling;
    for (const auto& i : instruments)
        if (!i.price_from.empty())
            r.price_proxy[i.symbol] = i.price_from;
    r.gas = sim.gas_paid();
    r.reverts = sim.reverts();
    r.impact_rejects = sim.impact_rejects();
    for (std::size_t v = 0; v < oms.counters().risk_rejects_by_verdict.size(); ++v)
        if (auto count = oms.counters().risk_rejects_by_verdict[v])
            r.reject_reasons.emplace_back(risk::to_string(static_cast<risk::Verdict>(v)), count);
    r.ended_active = oms.state() == risk::CircuitState::Active;

    std::vector<double> equity_usd(r.equity.size());
    std::transform(r.equity.begin(), r.equity.end(), equity_usd.begin(), usd);
    r.metrics = compute_metrics(usd(r.initial), r.times_ns, equity_usd);
    double years =
        static_cast<double>(r.last_ns - r.first_ns) / (static_cast<double>(kDayNs) * kDaysPerYear);
    r.turnover_per_year = usd(r.traded_notional) / usd(r.initial) / years;
    return r;
}

void write(const Result& r, const Params& p, const std::filesystem::path& out) {
    std::filesystem::create_directories(out);
    {
        DatasetWriter w(out / "equity");
        w.add("time_ns", std::span<const std::int64_t>(r.times_ns));
        w.add("equity", std::span<const std::int64_t>(r.equity));
        w.finish();
    }
    {
        std::vector<std::int64_t> ts, id, side, maker, price, qty, fee;
        for (const auto& f : r.fills) {
            ts.push_back(f.ts_ns);
            id.push_back(f.instrument_id);
            side.push_back(f.side == Side::Buy ? 1 : -1);
            maker.push_back(f.is_maker);
            price.push_back(f.price);
            qty.push_back(f.qty);
            fee.push_back(f.fee);
        }
        DatasetWriter w(out / "fills");
        w.add("ts_ns", std::span<const std::int64_t>(ts));
        w.add("instrument_id", std::span<const std::int64_t>(id));
        w.add("side", std::span<const std::int64_t>(side));
        w.add("is_maker", std::span<const std::int64_t>(maker));
        w.add("price", std::span<const std::int64_t>(price));
        w.add("qty", std::span<const std::int64_t>(qty));
        w.add("fee", std::span<const std::int64_t>(fee));
        w.finish();
    }

    {
        std::vector<std::int64_t> ts, id;
        std::vector<double> weight;
        for (const auto& t : r.targets) {
            ts.push_back(t.ts_ns);
            id.push_back(t.instrument_id);
            weight.push_back(t.weight);
        }
        DatasetWriter w(out / "targets");
        w.add("ts_ns", std::span<const std::int64_t>(ts));
        w.add("instrument_id", std::span<const std::int64_t>(id));
        w.add("weight", std::span<const double>(weight));
        w.finish();
    }

    using json = nlohmann::ordered_json;
    auto money = [](Money m) {
        return format_fixed(m, kMoneyExp);
    }; // 金额写成十进制字符串，不丢精度
    auto periods = [](const std::vector<Period>& list) {
        json a = json::array();
        for (const auto& x : list)
            a.push_back({{"period", x.label}, {"return", x.ret}});
        return a;
    };
    const Metrics& m = r.metrics;
    json reasons = json::object();
    for (const auto& [name, count] : r.reject_reasons)
        reasons[name] = count;
    json doc = {
        {"params",
         {{"capital", money(p.capital)},
          {"leverage_bp", p.leverage_bp},
          {"fee_mult_bp", p.fee_mult_bp},
          {"slip_mult_bp", p.slip_mult_bp},
          {"algo", p.algo == oms::Algo::Immediate ? "immediate" : "passive_then_cross"}}},
        {"range",
         {{"first_ns", r.first_ns}, {"last_ns", r.last_ns}, {"bars", r.bars}, {"days", m.days}}},
        {"equity",
         {{"initial", money(r.initial)},
          {"final", money(r.final_equity)},
          {"fees", money(r.fees)},
          {"funding", money(r.funding)}}},
        {"metrics",
         {{"total_return", m.total_return},
          {"annual_return_arithmetic", m.annual_return_arithmetic},
          {"volatility", m.volatility},
          {"sharpe", m.sharpe},
          {"sortino", m.sortino},
          {"max_drawdown", m.max_drawdown}}},
        {"trading",
         {{"orders", r.orders},
          {"maker_fills", r.maker_fills},
          {"taker_fills", r.taker_fills},
          {"traded_notional", money(r.traded_notional)},
          {"turnover_per_year", r.turnover_per_year},
          {"risk_rejects", r.risk_rejects},
          {"venue_rejects", r.venue_rejects},
          {"risk_reject_reasons", reasons},
          {"ended_active", r.ended_active}}},
        {"years", periods(m.years)},
        {"months", periods(m.months)},
    };
    for (const auto& [symbol, source] : r.price_proxy)
        doc["price_proxy"][symbol] = source;
    for (const auto& [symbol, minutes] : r.missing_minutes)
        doc["missing_minutes"][symbol] = minutes;
    if (r.rolling)
        doc["rolling"] = {{"close_outs", r.close_outs}};
    for (const auto& [symbol, n] : r.corp_actions)
        doc["corp_actions"][symbol] = {{"dividends", n.dividends},
                                       {"settled", n.settled},
                                       {"cash", money(n.cash)},
                                       {"splits", n.splits},
                                       {"close_outs", n.close_outs}};
    if (r.pool)
        doc["pool"] = {
            {"gas", money(r.gas)}, {"reverts", r.reverts}, {"impact_rejects", r.impact_rejects}};
    std::ofstream file(out / "result.json", std::ios::trunc);
    file << doc.dump(2) << '\n';
    if (!file)
        throw std::runtime_error("写 result.json 失败");
}

} // namespace quant::backtest

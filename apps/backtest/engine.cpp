#include "engine.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "quant/core/colfile.hpp"
#include "quant/core/refdata.hpp"
#include "quant/sim/sim.hpp"
#include "quant/wasm/input_log.hpp"
#include "quant/wasm/strategy_module.hpp"

namespace quant::backtest {

using namespace core;

namespace {

constexpr std::int64_t kMinuteNs = 60'000'000'000;
// 成员会变时，数据断开超过这么久就算下线：选币每半年一次，掉出名单的那段没有数据。
constexpr std::int64_t kOfflineNs = kDayNs;

struct Feed {
    Instrument info;
    Dataset bars;
    std::optional<Dataset> funding; // 只有永续有
    std::span<const std::int64_t> t, o, h, l, c, ft, fr,
        fp;                               // f 开头的是资金费：结算时间、费率、价格
    std::span<const double> v, liquidity; // 流动性和 gas 价只有池子有
    std::span<const std::int64_t> gas;
    std::size_t next = 0, end = 0; // 下一根还没用的行；用到哪一行为止
    std::int64_t close = 0;        // 最近一根的收盘价，0 表示还没有
    bool present = false;          // 当前这一分钟有没有数据
    bool online = false;           // 上线了，还没下线
    std::size_t next_funding = 0;
    std::int64_t last_rate = 0;

    Feed(Instrument i, const std::filesystem::path& dir)
        : info(std::move(i)), bars(dir / "bars"), t(bars.i64("open_time_ns")), o(bars.i64("open")),
          h(bars.i64("high")), l(bars.i64("low")), c(bars.i64("close")), v(bars.f64("volume")) {
        if (info.kind == Kind::Perp) {
            funding.emplace(dir / "funding");
            ft = funding->i64("funding_time_ns");
            fr = funding->i64("rate");
            fp = funding->i64("price");
        } else {
            liquidity = bars.f64("liquidity");
            gas = bars.i64("gas_price_wei");
        }
    }
};

double usd(Money m) {
    return static_cast<double>(m) / static_cast<double>(kMoneyOne);
}

} // namespace

Result run(const Params& p) {
    std::ifstream in(p.strategy, std::ios::binary);
    if (!in)
        throw std::runtime_error("打不开策略模块 " + p.strategy.string());
    std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
    wasm::StrategyModule strategy(bytes);
    std::optional<wasm::InputLogWriter> input_log;
    if (!p.input_log.empty())
        strategy.set_input_log(&input_log.emplace(p.input_log, 0, bytes));

    // 策略声明的每个品种都要有品种信息和数据
    auto refdata = load_refdata(p.refdata.string());
    std::vector<Feed> feeds;
    std::vector<Instrument> instruments;
    for (std::uint32_t id : strategy.spec().instruments) {
        auto it = std::find_if(refdata.begin(), refdata.end(),
                               [&](const Instrument& i) { return i.id == id; });
        if (it == refdata.end())
            throw wasm::StrategyError("refdata 里没有策略要的品种 " + std::to_string(id));
        feeds.emplace_back(*it, p.data / it->venue / it->symbol);
        instruments.push_back(*it);
    }
    bool pool = !instruments.empty() && instruments.front().kind == Kind::Spot;
    if (pool && p.leverage_bp > 10'000)
        throw std::invalid_argument("现货没有杠杆，--leverage 不能大于 1");

    bool rolling = strategy.spec().rolling;
    if (pool && rolling)
        throw wasm::StrategyError("成员会变的策略只能用永续");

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
    if (start >= stop)
        throw wasm::StrategyError("这几个品种没有共同的时间段");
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
    std::vector<oms::Command> cmds;
    std::vector<ExecReport> reports;
    std::vector<wasm::layout::BarInput> inputs;
    std::map<std::uint32_t, double> standing; // 每个品种当前生效的目标
    inputs.reserve(feeds.size());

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
            sim.on_bar(f.info.id, bar, reports);
        }
        settle(now);

        // 2. 资金费：结算时刻落在这一分钟的结束（含）之前的，都在这里结
        for (auto& f : feeds)
            for (; f.next_funding < f.ft.size() && f.ft[f.next_funding] <= now; ++f.next_funding) {
                f.last_rate = f.fr[f.next_funding];
                sim.on_funding(f.info.id, f.last_rate, f.fp[f.next_funding]);
            }

        // 成员会变时，这是它下线前的最后一根：持仓强制平掉。一直到回测结束都有数据的不算下线。
        if (rolling)
            for (auto& f : feeds) {
                std::int64_t next = f.next < f.t.size() ? f.t[f.next] : INT64_MAX;
                if (!f.present || now >= stop || next - open_time <= kOfflineNs)
                    continue;
                f.online = false;
                sim.close_out(f.info.id, now, reports);
                oms.on_closed_out(f.info.id);
                for (const auto& e : std::exchange(reports, {})) {
                    record_fill(e);
                    ++r.close_outs;
                }
                record_target(now, f.info.id, 0.0);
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
        inputs.clear();
        for (const auto& f : feeds) {
            if (!f.present)
                continue;
            std::size_t i = f.next - 1;
            int pe = f.info.price_exp;
            inputs.push_back({f.info.id, 0, f.t[i], to_double(f.o[i], pe), to_double(f.h[i], pe),
                              to_double(f.l[i], pe), to_double(f.c[i], pe), f.v[i],
                              to_double(f.last_rate, kMoneyExp), oms.position_weight(f.info.id)});
        }
        for (const auto& target : strategy.on_bar(now, inputs)) {
            if (pool && target.weight < 0)
                throw wasm::StrategyError("品种 " + std::to_string(target.instrument_id) +
                                          " 是现货，目标仓位不能是负数");
            if (!std::find_if(feeds.begin(), feeds.end(), [&](const Feed& f) {
                     return f.info.id == target.instrument_id;
                 })->online)
                continue; // 刚下线，或者还没上线：目标不生效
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
    if (r.pool)
        doc["pool"] = {
            {"gas", money(r.gas)}, {"reverts", r.reverts}, {"impact_rejects", r.impact_rejects}};
    std::ofstream file(out / "result.json", std::ios::trunc);
    file << doc.dump(2) << '\n';
    if (!file)
        throw std::runtime_error("写 result.json 失败");
}

} // namespace quant::backtest

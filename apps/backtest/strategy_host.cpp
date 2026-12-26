#include "strategy_host.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace quant::backtest {

using namespace core;

namespace {

constexpr std::int64_t kMinuteNs = 60'000'000'000, kHourNs = 60 * kMinuteNs;
constexpr std::int64_t kFlatBeforeNs = 2 * kHourNs; // 停盘前留出平仓的时间
constexpr std::int64_t kFlatAfterNs = kHourNs;      // 恢复后等价格稳下来
// 拆股换算以后，恢复的第一笔成交还和停盘前差这么多倍，就不是行情，是表里的时刻或股数错了
constexpr double kBadJump = 1.4;

double ratio_of(const CorpAction::Version& split) {
    return static_cast<double>(split.shares_new) / static_cast<double>(split.shares_old);
}

// 现在是不是在某次拆股前后的空仓窗口里。还没公布的拆股不知道，从公布那一刻算起。
bool around_split(const Instrument& i, std::int64_t now) {
    return std::ranges::any_of(i.actions, [&](const CorpAction& a) {
        return a.kind == CorpAction::Kind::Split && now >= a.effective_ns - kFlatBeforeNs &&
               now < a.resume_ns + kFlatAfterNs && a.known(now);
    });
}

} // namespace

StrategyHost::StrategyHost(std::span<const std::uint8_t> wasm, std::span<const Instrument> refdata,
                           wasm::Limits limits)
    : module_(wasm, limits) {
    for (std::uint32_t id : spec().instruments) {
        auto it = std::find_if(refdata.begin(), refdata.end(),
                               [&](const Instrument& i) { return i.id == id; });
        if (it == refdata.end())
            throw wasm::StrategyError("refdata 里没有策略要的品种 " + std::to_string(id));
        instruments_.push_back(*it);
        // 一个账户只在一个场所，实盘上配不出跨场所的策略。在回测和交易进程都要经过的这里拦，
        // 免得研究做完、上了模拟盘才发现
        if (const auto& first = instruments_.front(); it->venue != first.venue)
            throw wasm::StrategyError("一个策略只能用一个场所的品种，" + std::to_string(first.id) +
                                      " 在 " + first.venue + "，" + std::to_string(id) + " 在 " +
                                      it->venue);
    }
    if (spot() && spec().rolling)
        throw wasm::StrategyError("成员会变的策略只能用永续");
    inputs_.reserve(instruments_.size());
    tracks_.resize(instruments_.size());
}

void StrategyHost::begin(std::int64_t open_time_ns) {
    open_time_ns_ = open_time_ns;
    inputs_.clear();
}

void StrategyHost::add(std::size_t index, const HostBar& b) {
    const Instrument& info = instruments_[index];
    int pe = info.price_exp;
    wasm::layout::BarInput in{info.id,
                              0,
                              open_time_ns_,
                              to_double(b.open, pe),
                              to_double(b.high, pe),
                              to_double(b.low, pe),
                              to_double(b.close, pe),
                              b.volume,
                              to_double(b.funding_rate, kMoneyExp),
                              b.position_weight};
    if (!info.actions.empty()) // 不在名单里的那几段也要跟着走，回来时系数才接得上
        adjust(index, b.close, in);
    if (listed(info, open_time_ns_))
        inputs_.push_back(in);
}

// in 里的价格和成交量换算成连续的，再写上下一件公司行动。close 是这一根的收盘价（成交价）。
void StrategyHost::adjust(std::size_t index, std::int64_t close, wasm::layout::BarInput& in) {
    const Instrument& info = instruments_[index];
    Track& t = tracks_[index];
    const bool first = t.close == 0;
    // 上一次的收盘价。中间断开、一次过了好几件的话，每过一件都换成那件以后的价
    double last = first ? in.open : to_double(t.close, info.price_exp);
    const double before = t.price;                        // 这一根之前的系数
    double cum = std::numeric_limits<double>::infinity(); // 开、高、低里比它高的，还是除息前的价
    for (; t.next < info.actions.size(); ++t.next) {
        const CorpAction& a = info.actions[t.next];
        const bool split = a.kind == CorpAction::Kind::Split;
        if (first && (split ? a.price_ns() <= open_time_ns_ : a.price_ns() < open_time_ns_))
            continue; // 开跑之前的事。恢复那一分钟起已经全是新的价格
        // 到了时刻也要等第一笔成交：没有成交的分钟，行情里还是旧的价格
        if (a.price_ns() > open_time_ns_ || in.volume == 0)
            break;
        const CorpAction::Version* v = a.known(a.effective_ns);
        if (!v)
            v = &a.versions.front(); // 事后才查到的分红，价格照样跌过
        if (split) {
            const double ratio = ratio_of(*v);
            last /= ratio;
            const double jump = in.open / last;
            // 断开超过一天的不查，价格本来就可能差很多
            if (open_time_ns_ - t.at <= 24 * kHourNs && (jump > kBadJump || jump < 1 / kBadJump))
                throw std::runtime_error(
                    info.symbol + "：" + a.ex_date + " 拆股换算以后，恢复的价格还是停盘前的 " +
                    std::to_string(jump) + " 倍，corp_actions.json 里的恢复时刻或者股数不对");
            t.price *= ratio;
            t.volume *= ratio;
        } else {
            const double amount = to_double(v->amount, kMoneyExp);
            if (amount >= last)
                throw std::runtime_error(info.symbol + "：" + a.ex_date + " 每份分红 " +
                                         std::to_string(amount) + "，比价格还高");
            t.price *= last / (last - amount);
            if (a.price_ns() == open_time_ns_) // 这一分钟里先是除息前的价，后是除息后的价
                cum = last - amount / 2;
            last -= amount;
        }
    }
    for (double* x : {&in.open, &in.high, &in.low})
        *x *= *x > cum ? before : t.price;
    in.close *= t.price;
    std::tie(in.low, in.high) = std::minmax({in.open, in.high, in.low, in.close});
    in.volume /= t.volume;

    const std::int64_t now = open_time_ns_ + kMinuteNs;
    const CorpAction* next = nullptr;
    for (const auto& a : info.actions)
        if (a.effective_ns > now && (!next || a.effective_ns < next->effective_ns) && a.known(now))
            next = &a;
    if (next) {
        const bool split = next->kind == CorpAction::Kind::Split;
        const CorpAction::Version& v = *next->known(now);
        in.flags = split ? wasm::layout::kActionSplit : wasm::layout::kActionDividend;
        in.action_ns = next->effective_ns;
        in.action_ratio =
            split ? ratio_of(v) : to_double(v.amount, kMoneyExp) / to_double(close, info.price_exp);
    }
    t.close = close;
    t.at = open_time_ns_;
}

void StrategyHost::call(std::int64_t now_ns, bool warmup) {
    auto out = module_.on_bar(now_ns, inputs_, warmup);
    targets_.assign(out.begin(), out.end());
    if (!spot())
        return;
    for (const auto& t : targets_)
        if (t.weight < 0)
            throw wasm::StrategyError("品种 " + std::to_string(t.instrument_id) +
                                      " 是现货，目标仓位不能是负数");
}

// 要这根线开盘和收盘时都在名单里，目标才算数。
void StrategyHost::apply_members(std::int64_t now_ns) {
    for (const auto& i : instruments_) {
        const bool was = listed(i, open_time_ns_), is = listed(i, now_ns);
        if (was && is)
            continue;
        std::erase_if(targets_, [&](const wasm::Target& t) { return t.instrument_id == i.id; });
        if (was) // 策略自己要到下一次算的时候才知道它走了，日线的策略就是再拿一整天
            targets_.push_back({i.id, 0.0});
    }
}

// 进窗口时给一个 0，窗口里策略说的先记着，出来时换成它最后说的那个。
void StrategyHost::apply_splits(std::int64_t now_ns) {
    for (std::size_t k = 0; k < instruments_.size(); ++k) {
        const Instrument& i = instruments_[k];
        if (i.actions.empty())
            continue;
        Track& t = tracks_[k];
        const bool was = std::exchange(t.flat, around_split(i, now_ns));
        bool spoke = false;
        for (const auto& x : targets_)
            if (x.instrument_id == i.id) {
                t.said = x.weight;
                spoke = true;
            }
        if (t.flat) {
            std::erase_if(targets_, [&](const wasm::Target& x) { return x.instrument_id == i.id; });
            if (!was)
                targets_.push_back({i.id, 0.0});
        } else if (was && !spoke && t.said)
            targets_.push_back({i.id, *t.said});
    }
}

} // namespace quant::backtest

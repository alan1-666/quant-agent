// backtest --strategy x.wasm --data data/col --refdata data/refdata.json --out runs/x
//          [--from 2026-09-01] [--to 2026-12-01] [--capital 10000] [--leverage 1]
//          [--fee-mult 1] [--slip-mult 1] [--algo passive|immediate] [--input-log 文件]
// backtest --replay 输入日志 --strategy x.wasm --out runs/x [--refdata data/refdata.json]
//
// 日期是 UTC，--from 含、--to 不含。倍数最多四位小数。
// --input-log 顺便写一份策略输入日志；文件已经有了就接着追加，相当于重启了一次。
// --replay 不撮合，只把日志里的输入逐条喂给策略，写出每次的目标仓位（见 replay.hpp）。
// 成员会变的策略要带 --refdata：对齐测试得知道每个币哪几段时间在名单里。

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <stdexcept>
#include <string>

#include "engine.hpp"
#include "quant/wasm/strategy_module.hpp"
#include "replay.hpp"

using namespace quant;

namespace {

[[noreturn]] void usage(const std::string& why) {
    std::fprintf(stderr, "%s\n用法见 apps/backtest/main.cpp 开头\n", why.c_str());
    std::exit(2);
}

std::int64_t parse_date(const std::string& s) {
    int y = 0, m = 0, d = 0;
    char extra = 0;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2d%c", &y, &m, &d, &extra) != 3)
        usage("日期要写成 2026-09-01：" + s);
    using namespace std::chrono;
    year_month_day ymd{year{y}, month{static_cast<unsigned>(m)}, day{static_cast<unsigned>(d)}};
    if (!ymd.ok())
        usage("不是合法的日期：" + s);
    return sys_days{ymd}.time_since_epoch().count() * backtest::kDayNs;
}

std::int64_t parse_number(const std::string& s, int exp, const char* name) {
    auto v = core::parse_fixed(s, exp);
    if (!v || *v <= 0)
        usage(std::string("--") + name + " 要是正数，最多 " + std::to_string(exp) + " 位小数：" +
              s);
    return *v;
}

// 日志和模块对不上、日志损坏、模块装不上都是「没法重放」，退出码
// 1；策略当时就崩了的照样算重放成功。
int run_replay(const std::string& strategy, const std::string& log, const std::string& refdata,
               const std::string& out) {
    try {
        auto r = backtest::replay(strategy, log, refdata);
        if (r.rolling && refdata.empty())
            throw std::runtime_error("这个策略的成员会变，要带上交易进程当时用的 --refdata");
        backtest::write(r, out);
        std::printf("重放 %zu 次调用（%zu 次启动），输出 %zu 个目标仓位\n", r.calls.size(), r.boots,
                    r.targets.size());
        if (r.tail_bytes > 0)
            std::fprintf(stderr, "日志末尾有写了一半的 %llu 字节，没有重放\n",
                         static_cast<unsigned long long>(r.tail_bytes));
        for (const auto& t : r.traps)
            std::fprintf(stderr, "策略在 %lld 出错：%s\n", static_cast<long long>(t.ts_ns),
                         t.what.c_str());
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "重放失败：%s\n", e.what());
        return 1;
    }
}

} // namespace

int main(int argc, char** argv) {
    std::map<std::string, std::string> args;
    for (int i = 1; i < argc; i += 2) {
        if (std::strncmp(argv[i], "--", 2) != 0 || i + 1 >= argc)
            usage(std::string("参数不成对：") + argv[i]);
        args[argv[i] + 2] = argv[i + 1];
    }
    auto take = [&](const char* key, bool required = false) {
        auto it = args.find(key);
        if (it == args.end()) {
            if (required)
                usage(std::string("缺少 --") + key);
            return std::string();
        }
        std::string v = it->second;
        args.erase(it);
        return v;
    };

    backtest::Params p;
    p.strategy = take("strategy", true);
    if (auto log = take("replay"); !log.empty()) {
        std::string out = take("out", true), refdata = take("refdata");
        if (!args.empty())
            usage("重放时不能带 --" + args.begin()->first);
        return run_replay(p.strategy, log, refdata, out);
    }
    p.data = take("data", true);
    p.refdata = take("refdata", true);
    std::string out = take("out", true);
    if (auto v = take("from"); !v.empty())
        p.from_ns = parse_date(v);
    if (auto v = take("to"); !v.empty())
        p.to_ns = parse_date(v);
    if (auto v = take("capital"); !v.empty())
        p.capital = parse_number(v, core::kMoneyExp, "capital");
    if (auto v = take("leverage"); !v.empty())
        p.leverage_bp = parse_number(v, 4, "leverage");
    if (auto v = take("fee-mult"); !v.empty())
        p.fee_mult_bp = parse_number(v, 4, "fee-mult");
    if (auto v = take("slip-mult"); !v.empty())
        p.slip_mult_bp = parse_number(v, 4, "slip-mult");
    if (auto v = take("algo"); !v.empty()) {
        if (v != "passive" && v != "immediate")
            usage("--algo 只能是 passive 或 immediate");
        p.algo = v == "immediate" ? oms::Algo::Immediate : oms::Algo::PassiveThenCross;
    }
    p.input_log = take("input-log");
    if (!args.empty())
        usage("不认识的参数 --" + args.begin()->first);

    try {
        auto t0 = std::chrono::steady_clock::now();
        auto result = backtest::run(p);
        auto t1 = std::chrono::steady_clock::now();
        backtest::write(result, p, out);
        auto t2 = std::chrono::steady_clock::now();
        // 耗时只打印，不写进 result.json：它每次都不一样，写进去结果就不能逐字节复现了。
        double run_s = std::chrono::duration<double>(t1 - t0).count();
        std::fprintf(stderr, "回测 %.3f 秒（每秒 %.0f 万根 K 线），写结果 %.3f 秒\n", run_s,
                     static_cast<double>(result.bars) / run_s / 1e4,
                     std::chrono::duration<double>(t2 - t1).count());
        const auto& m = result.metrics;
        std::printf("%zu 根 K 线，%d 天；总收益 %.2f%%，夏普 %.2f，最大回撤 %.2f%%；成交 %zu 笔\n",
                    result.bars, m.days, m.total_return * 100, m.sharpe, m.max_drawdown * 100,
                    result.fills.size());
        if (!result.ended_active || result.risk_rejects > 0) {
            // 风控拦过单，说明策略有一段时间没能按自己的意图调仓，上面的收益数字不能直接用。
            std::fprintf(stderr,
                         "警告：风控拒绝了 %llu 次，结束时策略%s处于正常状态。原因见 result.json "
                         "的 risk_reject_reasons\n",
                         static_cast<unsigned long long>(result.risk_rejects),
                         result.ended_active ? "" : "不");
            return 3;
        }
        if (result.impact_rejects > 0) {
            std::fprintf(stderr, "警告：有 %llu 次单子太大、会把池内价格推过上限，被拒绝了\n",
                         static_cast<unsigned long long>(result.impact_rejects));
            return 3;
        }
    } catch (const wasm::LoadError& e) {
        std::fprintf(stderr, "回测失败：%s\n", e.what());
        return 4; // 策略自己的问题；和环境问题分开，批量打分时前者记 0 分，后者要停下来查
    } catch (const wasm::StrategyError& e) {
        std::fprintf(stderr, "回测失败：%s\n", e.what());
        return 4;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "回测失败：%s\n", e.what());
        return 1;
    }
    return 0;
}

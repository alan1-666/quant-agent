// 把录下来的原始帧满速喂给解析和归一化代码，量速度；线上出问题时用同一份文件复现。
//
//   mdbench market --venue binance_um [--refdata data/refdata.json] [--parser simdjson|nlohmann]
//                  [--bars-from <UTC 纳秒>] [--rounds 20] [--json] raw-…rec …
//   mdbench depth  [--book map|vector|ladder] [--parser simdjson|nlohmann] [--parse-only]
//                  [--seconds S] [--clone N] [--rounds 20] [--json] depth-…rec …
//
// market：trader 的 recorder 写的 raw-*.rec。--bars-from 只有 Uniswap 要，是录制时 K 线的起点：
//         trader 启动的那一分钟减去 history_minutes。
// depth：depth_record 写的 depth-*.rec。--clone 把每个品种复制成 N 份，当合成的全市场；复制出来的
//        全放在内存里，录制长的话用 --seconds 只取开头 S 秒。
// 文件按时间顺序给全。退出码：0 正常，1 文件坏了或结果不可重复，2 参数不对。

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "args.hpp"
#include "depth_books.hpp"
#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"
#include "replay.hpp"

using namespace quant;
using namespace quant::mdbench;

namespace {

// 按 core::Msg 里的顺序。
std::string type_name(std::size_t index) {
    static const std::vector<std::string> names{"Bbo", "Kline", "Funding", "MdStatus"};
    return index < names.size() ? names[index] : "类型 " + std::to_string(index);
}
static_assert(std::is_same_v<std::variant_alternative_t<0, core::Msg>, core::Bbo> &&
              std::is_same_v<std::variant_alternative_t<1, core::Msg>, core::Kline> &&
              std::is_same_v<std::variant_alternative_t<2, core::Msg>, core::Funding> &&
              std::is_same_v<std::variant_alternative_t<3, core::Msg>, core::MdStatus>);

nlohmann::ordered_json to_json(const Report& r) {
    nlohmann::ordered_json types = nlohmann::ordered_json::object();
    for (std::size_t i = 0; i < r.by_type.size(); ++i)
        if (r.by_type[i] > 0)
            types[type_name(i)] = r.by_type[i];
    return {{"frames", r.frames},
            {"bytes", r.bytes},
            {"failures", r.failures},
            {"first_error", r.first_error},
            {"messages", r.messages},
            {"by_type", types},
            {"digest", r.digest},
            {"rounds", r.rounds},
            {"frames_per_second", r.timing.frames_per_second},
            {"frames_per_second_slowest", r.timing.slowest},
            {"frames_per_second_fastest", r.timing.fastest},
            {"megabytes_per_second", r.timing.megabytes_per_second},
            {"mean_ns", r.timing.mean_ns},
            {"samples", r.samples},
            {"p50_ns", r.p50},
            {"p99_ns", r.p99},
            {"p999_ns", r.p999},
            {"max_ns", r.max},
            {"clock_step_ns", r.clock_step},
            {"notes", r.notes}};
}

void print(const Report& r) {
    std::printf("帧数      %zu，共 %zu 字节\n", r.frames, r.bytes);
    std::printf("解析失败  %zu%s%s\n", r.failures, r.failures > 0 ? "，" : "",
                r.first_error.c_str());
    std::printf("消息      %zu", r.messages);
    for (std::size_t i = 0; i < r.by_type.size(); ++i)
        if (r.by_type[i] > 0)
            std::printf("，%s %zu", type_name(i).c_str(), r.by_type[i]);
    std::printf("\n摘要      %s\n", r.digest.c_str());
    std::printf(
        "吞吐      每秒 %.0f 帧（最慢一轮 %.0f，最快 %.0f），%.0f MB/s，平均每帧 %.0f 纳秒\n",
        r.timing.frames_per_second, r.timing.slowest, r.timing.fastest,
        r.timing.megabytes_per_second, r.timing.mean_ns);
    std::printf(
        "每帧耗时  p50 %lld，p99 %lld，p99.9 %lld，最大 %lld 纳秒（%llu 个样本，时钟最小刻度 "
        "%lld 纳秒）\n",
        static_cast<long long>(r.p50), static_cast<long long>(r.p99),
        static_cast<long long>(r.p999), static_cast<long long>(r.max),
        static_cast<unsigned long long>(r.samples), static_cast<long long>(r.clock_step));
    for (const auto& note : r.notes)
        std::printf("说明      %s\n", note.c_str());
}

template <class T>
T choose(const std::string& name, const std::string& value,
         const std::vector<std::pair<std::string, T>>& options) {
    for (const auto& [text, v] : options)
        if (text == value)
            return v;
    throw std::invalid_argument("不认识的 " + name + "：" + value);
}

} // namespace

int main(int argc, char** argv) {
    Recording rec;
    MakePipeline make;
    int rounds = 0;
    bool json = false;
    try {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode != "market" && mode != "depth")
            throw std::invalid_argument("第一个参数要是 market 或 depth，用法见 "
                                        "apps/mdbench/mdbench.cpp 开头");
        Args args(argc, argv, 2);
        rounds = static_cast<int>(args.integer("--rounds", 20, 1, 1'000'000));
        json = args.flag("--json");
        const Json parser =
            choose<Json>("--parser", args.text("--parser", "simdjson"),
                         {{"simdjson", Json::Simdjson}, {"nlohmann", Json::Nlohmann}});
        MarketOptions market{.json = parser};
        DepthOptions depth{.json = parser};
        std::string refdata;
        int copies = 1;
        std::int64_t seconds = 0;
        if (mode == "market") {
            market.venue = core::venue_from(args.text("--venue", ""));
            market.bars_from_ns = args.integer("--bars-from", 0, 0, INT64_MAX);
            refdata = args.text("--refdata", "data/refdata.json");
        } else {
            depth.book = choose<BookKind>("--book", args.text("--book", "vector"),
                                          {{"map", BookKind::Map},
                                           {"vector", BookKind::Vector},
                                           {"ladder", BookKind::Ladder}});
            depth.parse_only = args.flag("--parse-only");
            copies = static_cast<int>(args.integer("--clone", 1, 1, 10'000));
            seconds = args.integer("--seconds", 0, 0, 1'000'000); // 0 = 全部
        }
        const auto files = args.rest();
        if (files.empty())
            throw std::invalid_argument("没有给文件");
        if (mode == "market") {
            for (const auto& i : core::load_refdata(refdata))
                if (i.venue == core::to_string(market.venue))
                    market.instruments.push_back(i);
            make = market_pipeline(std::move(market));
        }
        rec = load({files.begin(), files.end()});
        if (mode == "depth") {
            if (seconds > 0)
                keep_first(rec, seconds * 1'000'000'000);
            if (copies > 1)
                rec = clone_symbols(rec, copies);
            make = depth_pipeline(rec, depth);
        }
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "读不了：%s\n", e.what());
        return 1;
    }
    if (rec.tail_bytes > 0)
        std::fprintf(stderr, "文件末尾有 %zu 字节没写完，没有读\n", rec.tail_bytes);
    try {
        const Report r = measure(rec, make, rounds);
        if (json)
            std::printf("%s\n", to_json(r).dump(2).c_str());
        else
            print(r);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "量不了：%s\n", e.what());
        return 1;
    }
}

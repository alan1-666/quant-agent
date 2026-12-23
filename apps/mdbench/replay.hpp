#pragma once

// 把录下来的原始帧满速喂给解析、归一化代码，量每秒多少帧、每帧多久（架构文档 §10.1）。
//
// 帧先全部拷进内存，读文件的时间不算在内。解析本身和线上是同一份代码，时间用帧自带的收到时间，
// 所以同一份文件解析多少遍，得到的消息都一样；digest 就是解析结果的
// sha256。线上出问题时拿同一份文件重放，摘要对得上，才说明复现的是同一件事。

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"

namespace quant::mdbench {

struct Frame {
    std::int64_t recv_ts{};
    std::uint32_t conn{};
    std::string_view bytes; // 指向 Recording::storage
};

struct Recording {
    std::vector<Frame> frames;
    std::size_t bytes = 0;      // 帧内容的总长度
    std::size_t tail_bytes = 0; // 各文件末尾写了一半、没有读的字节
    std::vector<std::unique_ptr<char[]>> storage;
};

// 按给的顺序读。跨小时的录制要从头按顺序给全：解析器和盘口都是有状态的，从中间开始接不上。
// 文件坏了、版本不对、不是原始帧、一帧都没有，抛 std::runtime_error。
Recording load(const std::vector<std::filesystem::path>& files);
// 只留第一帧之后 ns 纳秒以内的，后面的扔掉。
void keep_first(Recording& rec, std::int64_t ns);

// 累加的 sha256。
class Digest {
public:
    Digest();
    ~Digest();
    Digest(const Digest&) = delete;
    Digest& operator=(const Digest&) = delete;
    void add(const void* data, std::size_t size);
    void add(const core::Msg& msg);
    std::string hex(); // 只能调一次

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 一条处理链：一帧进去，出来若干条消息。
class Pipeline {
public:
    virtual ~Pipeline() = default;
    // 解析失败返回 false，原因放在 error。只接住「数据不对」，别的异常照样往外抛。
    virtual bool feed(const Frame& frame, std::vector<core::Msg>& out) = 0;
    // feed 成功之后调一次，把这一帧解析出来、又不是消息的内容也算进摘要（增量深度用）。
    // 只在算摘要的那两遍里调，量速度时不调。
    virtual void describe(Digest&) const {}
    // 全部喂完之后调一次，把最后的状态也算进摘要（盘口用）。
    virtual void finish(Digest&) {}
    // 给人看的补充说明，一行一条。
    virtual std::vector<std::string> notes() const { return {}; }

    std::string error;
};
using MakePipeline = std::function<std::unique_ptr<Pipeline>()>;

struct Timing {
    double frames_per_second{}; // 各轮的中位数
    double slowest{}, fastest{};
    double megabytes_per_second{};
    double mean_ns{}; // 中位数那一轮，平均每帧多久
};
struct Report {
    std::size_t frames{}, bytes{}, failures{}, messages{};
    std::array<std::size_t, std::variant_size_v<core::Msg>> by_type{};
    std::string first_error; // 第一次失败：第几帧，什么原因
    std::string digest;
    std::vector<std::string> notes;
    int rounds{};
    Timing timing;
    // 每帧耗时，全部轮次合在一起。直方图的分位数最多偏大 3.2%。
    std::uint64_t samples{};
    std::int64_t p50{}, p99{}, p999{}, max{};
    std::int64_t clock_step{}; // 单调时钟最小能看出多少纳秒；比它细的差别在分位数里看不出来
};

// 先跑一遍算摘要（也当预热），再量 rounds 轮吞吐（整轮只看两次表）、rounds 轮每帧耗时，
// 最后再跑一遍核对摘要。两次摘要不同抛 std::runtime_error：解析结果不可重复，量出来的没有意义。
Report measure(const Recording& rec, const MakePipeline& make, int rounds);

// ---- 三家行情 ----

enum class Json { Simdjson, Nlohmann }; // 后者只给练习项 X4 对比用

struct MarketOptions {
    core::Venue venue{};
    std::vector<core::Instrument> instruments; // 只含这个场所的
    Json json = Json::Simdjson;
    // Uniswap 用：录制时 K 线的起点。要和录制时一样，否则接不上。
    std::int64_t bars_from_ns = 0;
};
// 和网关里收到一帧之后做的事一样：解析，K 线过 BarSequence，再过 Staleness。
// 有一处不一样：Hyperliquid 推送里的 K 线都没收盘，网关只拿来核对 REST 的线、不往外发；这里直接放进
// 结果，不过 BarSequence 和 Staleness，为的是让摘要管得到它。
// 不含定时的陈旧检查和 REST 补数，它们不是由帧触发的。
MakePipeline market_pipeline(MarketOptions options);

} // namespace quant::mdbench

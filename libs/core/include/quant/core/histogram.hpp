#pragma once

// 延迟直方图（架构文档 §10.1）。单位是纳秒。
//
// 只有一个线程写，别的线程（admin）随时可以读。计数是原子变量，但写的时候是「读出来加一再存回去」，
// 不用带锁的原子加：只有一个写者时结果一样，便宜得多。
//
// 分桶：每个 2 的幂之间再等分 32 格。32 以下每个值一格，往上每格的宽度不超过它下界的 1/32，
// 所以报出来的分位数最多比真值大 3.2%，不会偏小。整个 int64 范围都装得下，没有「超出范围」。

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace quant::core {

class Histogram {
    static constexpr int kSubBits = 5;
    static constexpr std::uint64_t kSub = 1u << kSubBits;

public:
    static constexpr std::size_t kBuckets = (63 - kSubBits + 1) * kSub;

    // 负数按 0 记。单调时钟算出来的耗时不会是负的，只有拿两台机器的时钟相减才可能。
    void record(std::int64_t ns) {
        const std::int64_t v = std::max<std::int64_t>(ns, 0);
        if (v > max_.load(std::memory_order_relaxed))
            max_.store(v, std::memory_order_relaxed);
        bump(sum_, static_cast<std::uint64_t>(v));
        bump(counts_[index_of(static_cast<std::uint64_t>(v))], 1);
    }

    std::uint64_t count() const { return total(load()); }
    std::int64_t max() const { return max_.load(std::memory_order_relaxed); }

    // 第 q 分位（0 < q ≤ 1），取「至少有 q 的样本不超过它」的那个值所在格的上界。没有样本时是 0。
    // 边写边读时，读到的可能比最新的少几条，对监控没有影响。
    std::int64_t quantile(double q) const {
        const Counts counts = load();
        const std::uint64_t n = total(counts);
        const auto rank = std::max<std::uint64_t>(
            static_cast<std::uint64_t>(std::ceil(q * static_cast<double>(n))), 1);
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i)
            if ((seen += counts[i]) >= rank)
                return std::min(static_cast<std::int64_t>(upper_of(i)), max());
        return max();
    }

    // 追加成 Prometheus 的 histogram 文本，单位换成秒，所以 name 要以 _seconds 结尾。
    // labels 形如 stage="parse"，可以为空。同名的几个直方图（不同 labels）共用一行
    // 「# TYPE <name> histogram」，由调用方在第一个之前写。
    // 桶的上界固定为 2^7-1 到 2^36-1 纳秒（127 纳秒到 69 秒），每次抓取都一样。
    void write_prometheus(std::string& out, std::string_view name, std::string_view labels) const {
        const Counts counts = load();
        const std::string base(name), tags(labels);
        const std::string sep = tags.empty() ? "" : ",", all = tags.empty() ? "" : "{" + tags + "}";
        std::uint64_t seen = 0;
        std::size_t i = 0;
        for (int bits = 7; bits <= 36; ++bits) {
            const std::uint64_t limit = std::uint64_t{1} << bits;
            for (; i < index_of(limit); ++i)
                seen += counts[i];
            out += base + "_bucket{" + tags + sep + "le=\"" + seconds(limit - 1) + "\"} " +
                   std::to_string(seen) + "\n";
        }
        const std::string n = std::to_string(total(counts));
        out += base + "_bucket{" + tags + sep + "le=\"+Inf\"} " + n + "\n";
        out += base + "_sum" + all + " " + seconds(sum_.load(std::memory_order_relaxed)) + "\n";
        out += base + "_count" + all + " " + n + "\n";
    }

    static constexpr std::size_t index_of(std::uint64_t v) {
        if (v < kSub)
            return v;
        const int shift = std::bit_width(v) - 1 - kSubBits; // 右移后落在 [32, 64)
        return (static_cast<std::size_t>(shift) + 1) * kSub + ((v >> shift) - kSub);
    }
    // 这一格里最大的值。
    static constexpr std::uint64_t upper_of(std::size_t i) {
        if (i < kSub)
            return i;
        const std::size_t shift = i / kSub - 1;
        return ((kSub + i % kSub + 1) << shift) - 1;
    }

private:
    using Counts = std::array<std::uint64_t, kBuckets>;

    static void bump(std::atomic<std::uint64_t>& a, std::uint64_t by) {
        a.store(a.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
    }
    Counts load() const {
        Counts out;
        for (std::size_t i = 0; i < kBuckets; ++i)
            out[i] = counts_[i].load(std::memory_order_relaxed);
        return out;
    }
    static std::uint64_t total(const Counts& counts) {
        std::uint64_t n = 0;
        for (auto c : counts)
            n += c;
        return n;
    }
    static std::string seconds(std::uint64_t ns) {
        char buf[40];
        std::snprintf(buf, sizeof buf, "%llu.%09llu",
                      static_cast<unsigned long long>(ns / 1'000'000'000),
                      static_cast<unsigned long long>(ns % 1'000'000'000));
        return buf;
    }

    std::array<std::atomic<std::uint64_t>, kBuckets> counts_{};
    std::atomic<std::uint64_t> sum_{0};
    std::atomic<std::int64_t> max_{0};
};

} // namespace quant::core

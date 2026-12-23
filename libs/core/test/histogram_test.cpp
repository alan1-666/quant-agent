#include "quant/core/histogram.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace quant::core;

namespace {

constexpr auto kMax = std::numeric_limits<std::int64_t>::max();

TEST(Histogram, BucketsCoverEverythingWithoutGaps) {
    EXPECT_EQ(Histogram::index_of(0), 0u);
    EXPECT_EQ(Histogram::index_of(kMax), Histogram::kBuckets - 1);
    EXPECT_EQ(Histogram::upper_of(Histogram::kBuckets - 1), static_cast<std::uint64_t>(kMax));
    // 每一格的上界属于这一格，上界加一属于下一格
    for (std::size_t i = 0; i + 1 < Histogram::kBuckets; ++i) {
        ASSERT_EQ(Histogram::index_of(Histogram::upper_of(i)), i);
        ASSERT_EQ(Histogram::index_of(Histogram::upper_of(i) + 1), i + 1);
    }
}

// 和「全部存下来再排序」的精确分位数比：不会偏小，最多偏大 1/32。
TEST(Histogram, QuantilesMatchExactSort) {
    std::mt19937_64 rng(7);
    std::lognormal_distribution<double> latency(9.0, 1.5); // 中位数约 8 微秒，长尾
    std::uniform_int_distribution<std::int64_t> tiny(0, 100);
    for (int kind = 0; kind < 3; ++kind) {
        auto h = std::make_unique<Histogram>();
        std::vector<std::int64_t> all;
        for (int i = 0; i < 200'000; ++i) {
            const std::int64_t v = kind == 0   ? static_cast<std::int64_t>(latency(rng))
                                   : kind == 1 ? tiny(rng)
                                               : static_cast<std::int64_t>(rng() >> 1);
            all.push_back(v);
            h->record(v);
        }
        std::ranges::sort(all);
        EXPECT_EQ(h->count(), all.size());
        EXPECT_EQ(h->max(), all.back());
        EXPECT_EQ(h->quantile(1.0), all.back());
        for (double q : {0.0001, 0.01, 0.5, 0.9, 0.99, 0.999, 0.9999}) {
            const auto rank =
                static_cast<std::size_t>(std::ceil(q * static_cast<double>(all.size())));
            const std::int64_t exact = all[rank - 1], got = h->quantile(q);
            EXPECT_GE(got, exact) << kind << " " << q;
            EXPECT_LE(got - exact, exact / 32) << kind << " " << q;
        }
    }
}

TEST(Histogram, EmptyAndNegative) {
    auto h = std::make_unique<Histogram>();
    EXPECT_EQ(h->count(), 0u);
    EXPECT_EQ(h->quantile(0.5), 0);
    h->record(-5);
    EXPECT_EQ(h->count(), 1u);
    EXPECT_EQ(h->quantile(0.5), 0);
}

TEST(Histogram, PrometheusText) {
    auto h = std::make_unique<Histogram>();
    for (std::int64_t v : {std::int64_t{127}, std::int64_t{128}, std::int64_t{1'500'000'000},
                           std::int64_t{100'000'000'000}})
        h->record(v);
    std::string text;
    h->write_prometheus(text, "hop_seconds", "stage=\"parse\"");
    // 上界是「小于等于」：127 落在第一桶，128 要到第二桶
    EXPECT_TRUE(text.starts_with("hop_seconds_bucket{stage=\"parse\",le=\"0.000000127\"} 1\n"
                                 "hop_seconds_bucket{stage=\"parse\",le=\"0.000000255\"} 2\n"))
        << text;
    // 2^30-1 纳秒是 1.07 秒，装不下 1.5 秒；100 秒超过最大的桶，只进 +Inf
    EXPECT_NE(text.find("le=\"1.073741823\"} 2\n"), std::string::npos);
    EXPECT_NE(text.find("le=\"2.147483647\"} 3\n"), std::string::npos);
    EXPECT_TRUE(text.ends_with("le=\"68.719476735\"} 3\n"
                               "hop_seconds_bucket{stage=\"parse\",le=\"+Inf\"} 4\n"
                               "hop_seconds_sum{stage=\"parse\"} 101.500000255\n"
                               "hop_seconds_count{stage=\"parse\"} 4\n"))
        << text;
    text.clear();
    h->write_prometheus(text, "x_seconds", "");
    EXPECT_TRUE(text.starts_with("x_seconds_bucket{le=\"0.000000127\"} 1\n"));
    EXPECT_NE(text.find("\nx_seconds_count 4\n"), std::string::npos);
}

// 一边写一边读：读到的个数只增不减，最后一条不少。TSan 下跑能证明没有数据竞争。
TEST(Histogram, CanBeReadWhileBeingWritten) {
    auto h = std::make_unique<Histogram>();
    constexpr int kCount = 1'000'000;
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (int i = 0; i < kCount; ++i)
            h->record(i % 5000);
        done = true;
    });
    std::uint64_t last = 0;
    bool monotonic = true, bounded = true;
    while (!done) {
        const auto n = h->count();
        monotonic = monotonic && n >= last;
        last = n;
        bounded = bounded && h->quantile(0.99) <= 5000;
    }
    writer.join();
    EXPECT_TRUE(monotonic);
    EXPECT_TRUE(bounded);
    EXPECT_EQ(h->count(), static_cast<std::uint64_t>(kCount));
}

} // namespace

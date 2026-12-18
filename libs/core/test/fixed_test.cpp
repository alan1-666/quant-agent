#include "quant/core/fixed.hpp"

#include <gtest/gtest.h>
#include <limits>

using namespace quant::core;

constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
constexpr auto kMin = std::numeric_limits<std::int64_t>::min();

TEST(Fixed, ParseExactDecimals) {
    EXPECT_EQ(parse_fixed("123.45", 2), 12345);
    EXPECT_EQ(parse_fixed("123", 2), 12300);
    EXPECT_EQ(parse_fixed("0.1", 1), 1);
    EXPECT_EQ(parse_fixed(".5", 1), 5);
    EXPECT_EQ(parse_fixed("5.", 1), 50);
    EXPECT_EQ(parse_fixed("-0.005", 3), -5);
    EXPECT_EQ(parse_fixed("+7", 0), 7);
    EXPECT_EQ(parse_fixed("0", 8), 0);
    EXPECT_EQ(parse_fixed("-0", 2), 0);
    EXPECT_EQ(parse_fixed("67123.10", 1), 671231); // 交易所爱补零
    EXPECT_EQ(parse_fixed("0.00100000", 3), 1);
}

TEST(Fixed, ParseRejectsWhatItCannotRepresentExactly) {
    EXPECT_EQ(parse_fixed("0.123", 2), std::nullopt); // 精度不够
    EXPECT_EQ(parse_fixed("0.1201", 2), std::nullopt);
    for (const char* bad :
         {"", "-", "+", ".", "1e5", "1,000", " 1", "1 ", "1.2.3", "--1", "abc", "0x10"})
        EXPECT_EQ(parse_fixed(bad, 2), std::nullopt) << bad;
    EXPECT_EQ(parse_fixed("1", -1), std::nullopt);
    EXPECT_EQ(parse_fixed("1", 19), std::nullopt);
}

TEST(Fixed, ParseHandlesTheEdgesOfInt64) {
    EXPECT_EQ(parse_fixed("9223372036854775807", 0), kMax);
    EXPECT_EQ(parse_fixed("-9223372036854775808", 0), kMin);
    EXPECT_EQ(parse_fixed("9223372036854775808", 0), std::nullopt);
    EXPECT_EQ(parse_fixed("-9223372036854775809", 0), std::nullopt);
    EXPECT_EQ(parse_fixed("92233720368.54775807", 8), kMax);
    EXPECT_EQ(parse_fixed("92233720369", 8), std::nullopt); // 补零时溢出
    EXPECT_EQ(parse_fixed("1", 18), pow10(18));
    EXPECT_EQ(parse_fixed("10", 18), std::nullopt);
}

TEST(Fixed, FormatPadsFractionAndKeepsSign) {
    EXPECT_EQ(format_fixed(12345, 2), "123.45");
    EXPECT_EQ(format_fixed(-5, 3), "-0.005");
    EXPECT_EQ(format_fixed(5, 0), "5");
    EXPECT_EQ(format_fixed(0, 2), "0.00");
    EXPECT_EQ(format_fixed(100, 2), "1.00");
    EXPECT_EQ(format_fixed(kMax, 0), "9223372036854775807");
    EXPECT_EQ(format_fixed(kMin, 0), "-9223372036854775808");
    EXPECT_EQ(format_fixed(kMin, 18), "-9.223372036854775808");
}

TEST(Fixed, FormatThenParseRoundTrips) {
    for (int exp : {0, 1, 3, 8, 18})
        for (std::int64_t raw : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1},
                                 std::int64_t{999}, std::int64_t{-1000001}, kMax, kMin})
            EXPECT_EQ(parse_fixed(format_fixed(raw, exp), exp), raw) << raw << " exp " << exp;
}

TEST(Fixed, ToDouble) {
    EXPECT_DOUBLE_EQ(to_double(12345, 2), 123.45);
    EXPECT_DOUBLE_EQ(to_double(-5, 3), -0.005);
    EXPECT_DOUBLE_EQ(to_double(7, 0), 7.0);
}

TEST(Fixed, FromDoubleTakesTheNearest) {
    EXPECT_EQ(from_double(0.1 + 0.2, 2), 30); // 0.30000000000000004
    EXPECT_EQ(from_double(123.45, 2), 12345);
    EXPECT_EQ(from_double(1.1, 2), 110);   // 1.1 × 100 = 110.00000000000001
    EXPECT_EQ(from_double(1.239, 2), 124); // 123.9
    EXPECT_EQ(from_double(0.125, 2), 13);  // 恰好一半：远离 0
    EXPECT_EQ(from_double(-0.125, 2), -13);
    EXPECT_EQ(from_double(2.675, 2), 268); // 2.675 存不准，但乘 100 后恰好是 267.5
    EXPECT_EQ(from_double(-7.0, 0), -7);
}

// 这就是不提供「向上取整」的原因：先乘再向上取，会多出一个最小单位。
TEST(Fixed, WhyThereIsNoRoundUpFromDouble) {
    volatile double price = 1.1;
    EXPECT_GT(price * 100.0, 110.0);
    EXPECT_EQ(std::ceil(price * 100.0), 111.0);
    // 正确做法：先取最近转成整数，再用整数按步长取整
    EXPECT_EQ(ceil_to_step(*from_double(price, 2), 10), 110);
}

TEST(Fixed, FromDoubleRejectsNonFiniteAndOutOfRange) {
    EXPECT_EQ(from_double(std::nan(""), 2), std::nullopt);
    EXPECT_EQ(from_double(INFINITY, 2), std::nullopt);
    EXPECT_EQ(from_double(-INFINITY, 2), std::nullopt);
    EXPECT_EQ(from_double(1e19, 0), std::nullopt);
    EXPECT_EQ(from_double(0x1p63, 0), std::nullopt);
    EXPECT_EQ(from_double(-0x1p63, 0), kMin);
    EXPECT_EQ(from_double(1e10, 10), std::nullopt);
    EXPECT_EQ(from_double(1.0, 19), std::nullopt);
}

TEST(Fixed, StepRoundingIsCorrectForNegatives) {
    EXPECT_EQ(floor_to_step(17, 5), 15);
    EXPECT_EQ(ceil_to_step(17, 5), 20);
    EXPECT_EQ(trunc_to_step(17, 5), 15);
    EXPECT_EQ(floor_to_step(-17, 5), -20);
    EXPECT_EQ(ceil_to_step(-17, 5), -15);
    EXPECT_EQ(trunc_to_step(-17, 5), -15);
    for (std::int64_t exact : {std::int64_t{-10}, std::int64_t{0}, std::int64_t{10}}) {
        EXPECT_EQ(floor_to_step(exact, 5), exact);
        EXPECT_EQ(ceil_to_step(exact, 5), exact);
        EXPECT_EQ(trunc_to_step(exact, 5), exact);
    }
    static_assert(floor_to_step(-1, 1000) == -1000 && ceil_to_step(1, 1000) == 1000);
}

TEST(Fixed, PriceAndQtyAreDistinctOrderedTypes) {
    EXPECT_LT(Price{100}, Price{101});
    EXPECT_EQ(Qty{5}, Qty{5});
    static_assert(!std::is_convertible_v<Price, Qty> &&
                  !std::is_convertible_v<std::int64_t, Price>);
    static_assert(std::is_trivially_copyable_v<Price> && sizeof(Price) == 8);
}

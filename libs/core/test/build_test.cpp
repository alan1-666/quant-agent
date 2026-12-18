#include "quant/core/build.hpp"

#include <gtest/gtest.h>

// 乘加如果被合并成一条 FMA 指令，中间结果不舍入，下面的差值就不是 0。
// 这条测试守着 -ffp-contract=off：有人删掉这个选项，arm64 上会变红。
TEST(Build, MultiplyAddIsNotContracted) {
    volatile double a = 1.0 + 0x1p-52, b = 1.0 - 0x1p-52;
    volatile double product = a * b;
    double separate = product - 1.0;
    double maybe_fused = a * b - 1.0;
    EXPECT_EQ(separate, maybe_fused);
}

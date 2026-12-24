// 拿链上真实发生过的交易重放：给定交易前的价格和流动性，算出来的结果要和链上记录逐位相等。

#include "quant/sim/univ3.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

using namespace quant::sim::univ3;

// 每行：类型 是否向下 交易前价格 流动性 交易后价格 投入 得到。
// 仓库里带约 600 笔；环境变量 QUANT_SWAPS 可以指向更大的一份（docs/notes/amm.md 有导出办法）。
TEST(Univ3, ReplaysRealSwapsBitForBit) {
    const char* file = std::getenv("QUANT_SWAPS");
    std::ifstream in(file ? file : QUANT_SWAPS_FIXTURE);
    ASSERT_TRUE(in);
    std::string kind;
    bool down = false;
    Int p, l, q, a_in, a_out;
    std::size_t n = 0, wrong = 0;
    while (in >> kind >> down >> p >> l >> q >> a_in >> a_out) {
        Swap s = kind == "exact_in"    ? exact_in(p, l, a_in, down, 500)
                 : kind == "exact_out" ? exact_out(p, l, a_out, down, 500)
                                       : to_price(p, l, q, 500);
        wrong += s.price_after != q || s.in != a_in || s.out != a_out;
        ++n;
    }
    EXPECT_TRUE(in.eof());
    EXPECT_GT(n, 500u);
    EXPECT_EQ(wrong, 0u);
    RecordProperty("swaps", static_cast<int>(n));
    std::printf("重放 %zu 笔真实交易，%zu 笔不一致\n", n, wrong);
}

TEST(Univ3, RefusesMoreThanThePoolHolds) {
    Int p = Int(1) << 96, l = 1'000'000; // 价格 1，区间里每一侧最多 l
    EXPECT_THROW(exact_out(p, l, l, false, 500), std::domain_error);
    EXPECT_THROW(exact_out(p, l, l, true, 500), std::domain_error);
    EXPECT_NO_THROW(exact_out(p, l, l - 1, false, 500));
}

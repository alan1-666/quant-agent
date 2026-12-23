// 端到端：假网关、真的 .wasm、模拟账户，整个进程的线程都在跑。

#include "world.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::trader;
using namespace quant::trader::test;

// 主链路：补历史、预热、恢复、下单、成交、结果文件，最后核心日志和策略输入日志都能重放。
TEST(EndToEnd, SeedStrategyWarmsUpTradesAndReplays) {
    // 种子策略要 168 根小时线。从 11:50 开始，12:00 收盘的那根线给出第一个目标
    World w(kNoon - 10 * kMinuteNs);
    w.config["history_minutes"] = 169 * 60;
    w.strategy(3, 101, bytes_of(QUANT_SEED_WASM));
    w.start();
    w.advance(30 * kSecondNs);
    EXPECT_EQ(w.account(101)["phase"], "waiting_target"); // 预热的输出不算数
    EXPECT_FALSE(w.holds(101));
    ASSERT_TRUE(w.advance_until([&] { return w.holds(101); }, 15 * kMinuteNs));
    EXPECT_GE(*w.now, kNoon);
    EXPECT_LE(*w.now, kNoon + 3 * kMinuteNs); // 挂单两分钟没成交就吃单
    w.advance(5 * kMinuteNs);
    const json a = w.account(101);
    EXPECT_EQ(a["phase"], "active");
    EXPECT_EQ(a["state"], "active");
    EXPECT_TRUE(w.fake->received().empty()); // 一条命令都没有到真网关
    w.stop();

    const auto fills = w.results("fill");
    ASSERT_FALSE(fills.empty());
    EXPECT_EQ(fills[0]["seq"], 1);
    EXPECT_EQ(fills[0]["mode"], "paper");
    std::int64_t held = 0;
    for (const auto& f : fills)
        held += f["side"].get<std::int64_t>() * f["qty"].get<std::int64_t>();
    EXPECT_EQ(w.saved_paper(101)["positions"][0]["position"], held);
    EXPECT_GT(w.results("equity").size(), 10u); // 每分钟一条
    EXPECT_TRUE(w.events("strategy_trapped").empty());
    EXPECT_EQ(w.events("strategy_loaded").size(), 1u);
    EXPECT_GT(w.check_replays(), 0u);
}

#include "quant/venues/uniswap_v3/feed.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include "fake_chain.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;
using namespace quant::venues::uniswap_v3::test;

namespace {

constexpr std::int64_t kMinute = 60'000'000'000;

std::string line(const core::Kline& k) {
    char buf[256];
    std::snprintf(buf, sizeof buf, "%lld %lld %lld %lld %lld %lld %a %lld",
                  static_cast<long long>(k.open_time_ns), static_cast<long long>(k.open),
                  static_cast<long long>(k.high), static_cast<long long>(k.low),
                  static_cast<long long>(k.close), static_cast<long long>(k.volume), k.liquidity,
                  static_cast<long long>(k.gas_price_wei));
    return buf;
}

std::vector<std::string> expected_bars() {
    std::istringstream in(fixture("bars.txt"));
    std::vector<std::string> out;
    for (std::string s; std::getline(in, s);)
        out.push_back(s);
    return out;
}

class FeedTest : public testing::Test {
protected:
    FakeChain chain;
    FakeNode node{chain};
    std::vector<core::Msg> out;

    FeedConfig config(std::int64_t from_ns, std::int64_t chunk = 1'000) {
        return {.instrument = weth_usdc(),
                .pool = "0xC6962004f452bE9203591991D15f6b388e09E8D0",
                .bars_from_ns = from_ns,
                .confirmations = 4,
                .log_chunk = chunk};
    }
    std::int64_t now_ns() { return chain.head().time_s * 1'000'000'000; }
    void step(Feed& f) { f.on_frame(now_ns(), node.handle(f.request().body), out); }
    // 一直问到没有东西可补。
    void catch_up(Feed& f) {
        int n = 0;
        do {
            step(f);
            ASSERT_LT(++n, 500) << "补不完";
        } while (f.request().calls > 2); // 只剩链头和价格要问
        EXPECT_FALSE(f.busy());
    }
    std::vector<std::string> bars() const {
        std::vector<std::string> lines;
        for (const core::Msg& m : out)
            if (const auto* k = std::get_if<core::Kline>(&m))
                lines.push_back(line(*k));
        return lines;
    }
    void expect_node_error(Feed& f, const std::string& text) {
        try {
            step(f);
            ADD_FAILURE() << "应当报错";
        } catch (const NodeError& e) {
            EXPECT_NE(std::string(e.what()).find(text), std::string::npos) << e.what();
        }
    }
};

} // namespace

// 同一段真实事件，和研究侧 bars.py 算出来的逐字段相等。分段大小、节点给不给时间都不影响结果。
TEST_F(FeedTest, MatchesResearchBarsOnRealEvents) {
    chain.load_events();
    // 链头要再往后走几个块，最后一根才过确认数
    FakeChain::Block last = chain.head();
    last.hash.clear();
    last.number += 4;
    chain.blocks[last.number] = last;
    const std::vector<std::string> want = expected_bars();
    ASSERT_EQ(want.size(), 15U);
    const std::int64_t from = std::stoll(want[0]);
    for (std::int64_t chunk : {60, 300, 1'000, 20'000}) {
        for (bool times : {false, true}) {
            chain.log_times = times;
            chain.reverse_logs = times;
            out.clear();
            Feed f(config(from, chunk));
            catch_up(f);
            EXPECT_EQ(bars(), want) << chunk << " " << times;
            EXPECT_EQ(f.conflicts(), 0U);
        }
    }
    // 从中间开始要，给出来的是同样的后半段
    out.clear();
    Feed f(config(std::stoll(want[6]), 500));
    catch_up(f);
    EXPECT_EQ(bars(), std::vector<std::string>(want.begin() + 6, want.end()));
}

TEST_F(FeedTest, BackfillThenLive) {
    const std::int64_t t0 = 1'800'000'000; // 整分钟
    chain.genesis(t0 - 600, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 60; ++i) {
        chain.mine(10);
        if (i % 7 == 0)
            chain.foreign_swap(i % 2 == 0, 3 + i);
    }
    Feed f(config((t0 - 300) * 1'000'000'000, 30));
    catch_up(f);
    EXPECT_EQ(bars().size(), 4U); // 最后 4 个块还没确认，t0 前的那一分钟没收
    const auto count = [&] { return bars().size(); };
    for (int i = 0; i < 4; ++i) {
        chain.mine(1);
        catch_up(f);
    }
    EXPECT_EQ(count(), 5U);
    chain.foreign_swap(false, 9);
    chain.mine(60);
    for (int i = 0; i < 5; ++i) {
        chain.mine(0);
        catch_up(f);
    }
    EXPECT_EQ(count(), 6U);
    std::int64_t next = (t0 - 300) * 1'000'000'000;
    std::int64_t close = 0;
    for (const core::Msg& m : out) {
        if (const auto* k = std::get_if<core::Kline>(&m)) {
            EXPECT_EQ(k->open_time_ns, next);
            if (close != 0)
                EXPECT_EQ(k->open, close);
            next += kMinute;
            close = k->close;
        } else if (const auto* b = std::get_if<core::Bbo>(&m)) {
            EXPECT_GT(b->bid, 0);
            EXPECT_EQ(b->bid, b->ask);
        }
    }
}

// 起点之前很久没有成交：自己往更早找。
TEST_F(FeedTest, LooksFurtherBackWhenPoolIsQuiet) {
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 20'000, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 200; ++i)
        chain.mine(100);
    chain.mine(100);
    for (int i = 0; i < 4; ++i)
        chain.mine(0);
    Feed f(config(t0 * 1'000'000'000 - 3 * kMinute));
    catch_up(f);
    ASSERT_GE(bars().size(), 3U);
    EXPECT_EQ(std::stoll(bars()[0]), t0 * 1'000'000'000 - 3 * kMinute);
}

// 想要的第一分钟里才有第一笔成交：开盘价要用更早的那笔，不能把半截的一分钟当成完整的。
TEST_F(FeedTest, FirstBarIsNeverPartial) {
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 5'000, kSqrtPrice);
    chain.foreign_swap(true, 5'000);
    chain.mine(4'000);
    chain.mine(850); // t0 − 150 秒，在 t0 − 3 分钟开始的那一分钟的中间
    chain.foreign_swap(false, 90'000);
    for (int i = 0; i < 20; ++i)
        chain.mine(10);
    Feed f(config((t0 - 180) * 1'000'000'000));
    catch_up(f);
    std::vector<core::Kline> k;
    for (const core::Msg& m : out)
        if (const auto* x = std::get_if<core::Kline>(&m))
            k.push_back(*x);
    ASSERT_GE(k.size(), 2U);
    EXPECT_EQ(k[0].open_time_ns, (t0 - 180) * 1'000'000'000);
    EXPECT_GT(k[0].open, k[0].close); // 开盘是上一笔的价格，收盘是这一笔的
    EXPECT_EQ(k[0].high, k[0].open);
}

// 区间是左闭右开：上界正好等于现在的 tick，不影响流动性；下界正好等于就影响。
// 判错了，推出来的流动性会和合约的不一样，直接报错。
TEST_F(FeedTest, MintCountsOnlyWhenRangeHoldsThePrice) {
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 600, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 60; ++i)
        chain.mine(10);
    Feed f(config((t0 - 300) * 1'000'000'000));
    catch_up(f);
    const std::int32_t tick = chain.head().pool.tick;
    const auto before = chain.head().pool.liquidity;
    chain.mint(tick - 10, tick, 1'000);
    chain.mint(tick + 1, tick + 10, 1'000);
    chain.mint(tick, tick + 1, 7);
    EXPECT_TRUE(chain.head().pool.liquidity == before + 7);
    for (int i = 0; i < 6; ++i) {
        chain.mine(1);
        catch_up(f);
    }
    EXPECT_EQ(f.request().calls, 2);
}

TEST_F(FeedTest, DetectsReorgAndMissedEvents) {
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 600, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 60; ++i)
        chain.mine(10);
    Feed f(config((t0 - 300) * 1'000'000'000));
    catch_up(f);
    const std::size_t before = bars().size();

    // 处理过的块换了内容
    const auto saved = chain.blocks;
    for (auto& [n, b] : chain.blocks)
        b.fork = 1;
    chain.mine(1);
    step(f); // 这一次才知道有新块
    expect_node_error(f, "回滚");
    f.reset(); // 从头对：给过的不再给，内容一样就没有冲突
    catch_up(f);
    EXPECT_EQ(bars().size(), before);
    EXPECT_EQ(f.conflicts(), 0U);

    // 少给一条日志：推出来的价格和合约自己的对不上
    chain.foreign_swap(false, 50);
    const auto logs = chain.logs;
    chain.logs.pop_back();
    chain.mine(1);
    for (int i = 0; i < 3; ++i)
        chain.mine(1);
    EXPECT_THROW(for (int i = 0; i < 3; ++i) step(f), NodeError);
    chain.logs = logs; // 换个好节点就好了，不用重来
    catch_up(f);
    chain.mine(60);
    for (int i = 0; i < 5; ++i) {
        chain.mine(0);
        catch_up(f);
    }
    EXPECT_GT(bars().size(), before);
    EXPECT_EQ(f.conflicts(), 0U);
}

TEST_F(FeedTest, HalvesTheRangeWhenNodeLimitsLogs) {
    chain.load_events();
    chain.max_logs = 5;
    Feed f(config(std::stoll(expected_bars()[0]), 20'000));
    catch_up(f);
    EXPECT_GE(bars().size(), 14U);
    EXPECT_EQ(bars()[0], expected_bars()[0]);
}

TEST_F(FeedTest, LaggingNodeDoesNotRewindPrice) {
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 600, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 300; ++i)
        chain.mine(2);
    Feed f(config((t0 - 300) * 1'000'000'000));
    catch_up(f);
    out.clear();
    node.lag = 3; // 差几个块：忽略
    step(f);
    EXPECT_TRUE(out.empty());
    node.lag = 200;
    expect_node_error(f, "落后");
}

TEST_F(FeedTest, RejectsBadAnswers) {
    chain.load_events();
    Feed f(config(std::stoll(expected_bars()[0])));
    for (const char* bad :
         {"", "{}", "[]", "[1]", "null", R"([{"id":1,"result":null},{"id":2,"result":"0x"}])",
          R"({"error":{"code":-32005,"message":"rate limited"}})"}) {
        EXPECT_THROW(f.on_frame(1, bad, out), NodeError) << bad;
    }
    EXPECT_TRUE(out.empty());
    // 价格是 0 的 slot0
    std::string body = node.handle(f.request().body);
    json doc = json::parse(body);
    std::string slot0 = doc[1]["result"];
    slot0.replace(2, 64, std::string(64, '0'));
    doc[1]["result"] = slot0;
    EXPECT_THROW(f.on_frame(1, doc.dump(), out), NodeError);
    EXPECT_TRUE(out.empty());
    EXPECT_THROW(Feed(config(0)), std::invalid_argument);
}

// 重新生成 fuzz/corpus/uniswap_parse（格式改了才需要）：
//   CORPUS_DIR=fuzz/corpus/uniswap_parse uniswap_v3_test --gtest_also_run_disabled_tests
//       --gtest_filter=FeedTest.DISABLED_WriteFuzzCorpus
TEST_F(FeedTest, DISABLED_WriteFuzzCorpus) {
    const char* dir = std::getenv("CORPUS_DIR");
    ASSERT_TRUE(dir);
    const auto record = [&](const std::string& name, std::int64_t from, int frames) {
        std::ofstream file(std::string(dir) + "/" + name);
        file << from << "\n";
        Feed f(config(from));
        for (int i = 0; i < frames; ++i) {
            const std::string frame = node.handle(f.request().body);
            file << frame << "\n";
            f.on_frame(now_ns(), frame, out);
        }
        EXPECT_GE(bars().size(), 2U) << name; // 语料要能走到出 K 线那一步
        out.clear();
        file << R"({"jsonrpc":"2.0","id":null,"error":{"code":-32005,"message":"limit"}})" << "\n";
    };
    const std::int64_t t0 = 1'800'000'000;
    chain.genesis(t0 - 600, kSqrtPrice);
    chain.foreign_swap(true, 5);
    for (int i = 0; i < 60; ++i) {
        chain.mine(10);
        chain.foreign_swap(i % 3 == 0, 3 + i);
    }
    record("synthetic", (t0 - 300) * 1'000'000'000, 8);
    chain = {};
    chain.load_events(); // 真实事件，里面有 Mint 和 Burn
    record("real", std::stoll(expected_bars()[2]), 14);
    chain.log_times = true;
    record("real_with_times", std::stoll(expected_bars()[9]), 8);
}

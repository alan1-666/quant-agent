#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "quant/core/recfile.hpp"
#include "quant/core/refdata.hpp"
#include "replay.hpp"

namespace quant::mdbench {
namespace {

namespace fs = std::filesystem;

const fs::path kFixtures = QUANT_MDBENCH_FIXTURES;
// 夹具录制时 K 线的起点：2026-12-23 18:14:00 UTC。
constexpr std::int64_t kBarsFrom = 1'798'049'640'000'000'000;

MarketOptions options(core::Venue venue, Json json = Json::Simdjson) {
    MarketOptions o{.venue = venue, .json = json, .bars_from_ns = kBarsFrom};
    for (const auto& i : core::load_refdata(kFixtures / "refdata.json"))
        if (i.venue == core::to_string(venue))
            o.instruments.push_back(i);
    return o;
}
Recording fixture(const char* name) {
    return load({kFixtures / name});
}
// 一条手写的帧。bytes 要活得比返回值久。
Frame frame(std::string_view bytes, std::int64_t ts = 1'798'050'000'000'000'000) {
    return {.recv_ts = ts, .conn = 1, .bytes = bytes};
}
std::string digest_of(const std::vector<core::Msg>& msgs) {
    Digest d;
    for (const auto& m : msgs)
        d.add(m);
    return d.hex();
}

struct TempFile {
    fs::path path;
    explicit TempFile(const char* name)
        : path(fs::path(testing::TempDir()) / (std::string("mdbench-") + name)) {
        fs::remove(path);
    }
    ~TempFile() { fs::remove(path); }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
};

// 摘要写死在这里：Mac 和 Linux 上解析出来的要逐字节相同，改了解析代码也要在这里看得见。
TEST(Replay, FixturesGiveTheSameMessagesEveryTime) {
    struct Case {
        core::Venue venue;
        const char* file;
        std::size_t frames, messages;
        const char* digest;
    };
    for (const Case& c : {
             Case{core::Venue::BinanceUm, "binance_um.rec", 300, 302,
                  "b2a5edc7e4dd3d2013d437884b747c0860fe5522b2da8682168baf8846eb1190"},
             Case{core::Venue::Hyperliquid, "hyperliquid.rec", 300, 299,
                  "1e6b3687c2e95808fb8bf99952d9f1a9e14f2929509529a713a705abcfa923e7"},
             Case{core::Venue::UniswapV3Arb, "uniswap_v3_arb.rec", 12, 20,
                  "0676dc680b42c5247fd460c428fb33001525c8ce08b80fb42f326e604b04f91f"},
         }) {
        SCOPED_TRACE(c.file);
        const Report r = measure(fixture(c.file), market_pipeline(options(c.venue)), 2);
        EXPECT_EQ(r.frames, c.frames);
        EXPECT_EQ(r.messages, c.messages);
        EXPECT_EQ(r.failures, 0u) << r.first_error;
        EXPECT_EQ(r.digest, c.digest);
        EXPECT_EQ(r.samples, 2 * c.frames);
        EXPECT_GT(r.timing.frames_per_second, 0);
        EXPECT_LE(r.p50, r.p99);
        EXPECT_LE(r.p999, r.max);
    }
}

// X4 的前提：两种 JSON 库对同一帧给出的消息逐字节相同。
TEST(Replay, BothJsonLibrariesAgreeOnEveryFrame) {
    for (const auto& [venue, file] : {std::pair{core::Venue::BinanceUm, "binance_um.rec"},
                                      std::pair{core::Venue::Hyperliquid, "hyperliquid.rec"}}) {
        const Recording rec = fixture(file);
        const auto a = market_pipeline(options(venue))();
        const auto b = market_pipeline(options(venue, Json::Nlohmann))();
        std::vector<core::Msg> x, y;
        std::size_t messages = 0;
        for (std::size_t i = 0; i < rec.frames.size(); ++i) {
            x.clear();
            y.clear();
            ASSERT_TRUE(a->feed(rec.frames[i], x)) << a->error;
            ASSERT_TRUE(b->feed(rec.frames[i], y)) << b->error;
            ASSERT_EQ(digest_of(x), digest_of(y)) << file << " 第 " << i << " 帧";
            messages += x.size();
        }
        EXPECT_GT(messages, rec.frames.size() / 2);
    }
}

// 不对的帧两边都要认出来，不能一边放过一边报错，否则比的就不是同一件事。
TEST(Replay, BothJsonLibrariesRejectTheSameBadFrames) {
    const std::vector<std::string> binance{
        "",
        "not json",
        "[]",
        R"({"stream":"btcusdt@bookTicker"})",
        // 缺字段、类型不对、价格不是正数、买一不低于卖一、小数位太多、没登记的品种
        R"({"stream":"x","data":{"e":"bookTicker","s":"BTCUSDT","b":"1.00","B":"1","a":"2.00","T":1,"E":1}})",
        R"({"stream":"x","data":{"e":"bookTicker","s":"BTCUSDT","b":1.00,"B":"1","a":"2.00","A":"1","T":1,"E":1}})",
        R"({"stream":"x","data":{"e":"bookTicker","s":"BTCUSDT","b":"0","B":"1","a":"2.00","A":"1","T":1,"E":1}})",
        R"({"stream":"x","data":{"e":"bookTicker","s":"BTCUSDT","b":"1.001","B":"1","a":"2.00","A":"1","T":1,"E":1}})",
        R"({"stream":"x","data":{"e":"bookTicker","s":"NOPEUSDT","b":"1.00","B":"1","a":"2.00","A":"1","T":1,"E":1}})",
        R"({"stream":"x","data":{"e":"markPriceUpdate","E":1,"s":"BTCUSDT","p":"-1","i":"1","r":"0.0001","T":1}})",
        R"({"stream":"x","data":{"e":"kline","E":1,"s":"BTCUSDT","k":{"t":61000,"s":"BTCUSDT","i":"1m","o":"1","c":"1","h":"1","l":"1","v":"1","x":true}}})",
    };
    const std::vector<std::string> hyperliquid{
        "",
        "not json",
        "{}",
        R"({"channel":"bbo","data":{"coin":"BTC","time":1}})",
        R"({"channel":"bbo","data":{"coin":"NOPE","time":1,"bbo":[{"px":"1.0","sz":"1","n":1},{"px":"2.0","sz":"1","n":1}]}})",
        R"({"channel":"bbo","data":{"coin":"BTC","time":1,"bbo":[{"px":"-1.0","sz":"1","n":1},{"px":"2.0","sz":"1","n":1}]}})",
        R"({"channel":"candle","data":{"t":61000,"T":1,"s":"BTC","i":"1m","o":"1","c":"1","h":"1","l":"1","v":"1","n":1}})",
    };
    for (const auto& [venue, frames] : {std::pair{core::Venue::BinanceUm, &binance},
                                        std::pair{core::Venue::Hyperliquid, &hyperliquid}}) {
        int rejected = 0;
        for (const auto& text : *frames) {
            const auto a = market_pipeline(options(venue))();
            const auto b = market_pipeline(options(venue, Json::Nlohmann))();
            std::vector<core::Msg> x, y;
            const bool ok = a->feed(frame(text), x);
            EXPECT_EQ(ok, b->feed(frame(text), y)) << text << "\n" << a->error << "\n" << b->error;
            EXPECT_EQ(digest_of(x), digest_of(y)) << text;
            rejected += !ok;
        }
        EXPECT_GE(rejected, static_cast<int>(frames->size()) - 1);
    }
}

TEST(Replay, BadFramesAreCountedAndChangeTheDigest) {
    Recording rec = fixture("binance_um.rec");
    const auto make = market_pipeline(options(core::Venue::BinanceUm));
    const Report good = measure(rec, make, 1);
    rec.frames[10].bytes = "{\"stream\":";
    rec.frames[20].bytes = "oops";
    const Report bad = measure(rec, make, 1);
    EXPECT_EQ(bad.failures, 2u);
    EXPECT_TRUE(bad.first_error.starts_with("第 11 帧：")) << bad.first_error;
    EXPECT_NE(bad.digest, good.digest);

    // 多一条坏帧，消息一条没变，摘要也要变
    rec = fixture("binance_um.rec");
    rec.frames.push_back(frame("oops"));
    const Report extra = measure(rec, make, 1);
    EXPECT_EQ(extra.messages, good.messages);
    EXPECT_NE(extra.digest, good.digest);
}

// 解析结果每次不一样（比如用了没初始化的内存）时，不能照样给出数字。
TEST(Replay, UnrepeatableResultsAreAnError) {
    struct Counter final : Pipeline {
        std::int64_t& n;
        explicit Counter(std::int64_t& x) : n(x) {}
        bool feed(const Frame&, std::vector<core::Msg>& out) override {
            out.emplace_back(core::Bbo{.bid = ++n});
            return true;
        }
    };
    std::int64_t n = 0;
    EXPECT_THROW(measure(
                     fixture("binance_um.rec"), [&] { return std::make_unique<Counter>(n); }, 1),
                 std::runtime_error);
}

TEST(Replay, DamagedFilesAreRejected) {
    std::ifstream in(kFixtures / "binance_um.rec", std::ios::binary);
    const std::string good{std::istreambuf_iterator<char>(in), {}};
    ASSERT_GT(good.size(), 200u);
    const TempFile f("damaged.rec");
    const auto write = [&](const std::string& bytes) {
        std::ofstream(f.path, std::ios::binary) << bytes;
    };
    const auto with = [&](std::size_t at, char c) {
        std::string s = good;
        s[at] = c;
        return s;
    };
    write(with(0, 'X')); // 魔数
    EXPECT_THROW(load({f.path}), std::runtime_error);
    write(with(4, 9)); // 文件格式版本
    EXPECT_THROW(load({f.path}), std::runtime_error);
    write(with(12, 9)); // 不认识的种类
    EXPECT_THROW(load({f.path}), std::runtime_error);
    write(with(88 + 3, 0x7f)); // 第一帧的长度大得离谱
    EXPECT_THROW(load({f.path}), std::runtime_error);
    write(good.substr(0, 88)); // 只有文件头
    EXPECT_THROW(load({f.path}), std::runtime_error);
    EXPECT_THROW(load({kFixtures / "没有这个文件.rec"}), std::runtime_error);
    {
        fs::remove(f.path);
        core::RecWriter w(f.path, core::RecKind::Market, "test");
        w.write(core::Bbo{.recv_ts = 1});
    }
    EXPECT_THROW(load({f.path}), std::runtime_error); // 归一化之后的，不是原始帧

    // 最后一帧没写完：前面的照读，剩下多少字节要说出来
    write(good.substr(0, good.size() - 5));
    const Recording cut = load({f.path});
    EXPECT_EQ(cut.frames.size() + 1, fixture("binance_um.rec").frames.size());
    EXPECT_GT(cut.tail_bytes, 0u);
}

TEST(Replay, OptionsThatCannotWorkAreRejected) {
    MarketOptions none{.venue = core::Venue::BinanceUm};
    EXPECT_THROW(market_pipeline(none), std::invalid_argument);
    MarketOptions pool = options(core::Venue::UniswapV3Arb);
    pool.bars_from_ns = 0;
    EXPECT_THROW(market_pipeline(pool), std::invalid_argument);
    EXPECT_THROW(market_pipeline(options(core::Venue::UniswapV3Arb, Json::Nlohmann)),
                 std::invalid_argument);
    EXPECT_THROW(
        measure(fixture("binance_um.rec"), market_pipeline(options(core::Venue::BinanceUm)), 0),
        std::invalid_argument);
}

} // namespace
} // namespace quant::mdbench

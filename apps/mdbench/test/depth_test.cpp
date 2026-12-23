#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "depth_books.hpp"
#include "depth_recorder.hpp"
#include "fake_depth.hpp"
#include "quant/core/clock.hpp"

namespace quant::mdbench {
namespace {

using namespace std::chrono_literals;
using core::Side;
using test::FakeDepth;
namespace fs = std::filesystem;

std::vector<core::Instrument> two() {
    return parse_symbols_frame(R"({"symbols":[["AAAUSDT",2,3,1],["BBBUSDT",2,3,1]]})");
}
std::string update(const char* symbol, int from, int to, int prev, const char* bids = "[]",
                   const char* asks = "[]", int ms = 0) {
    return R"({"stream":"x","data":{"e":"depthUpdate","E":)" + std::to_string(ms ? ms : to) +
           R"(,"T":1,"s":")" + symbol + R"(","U":)" + std::to_string(from) + R"(,"u":)" +
           std::to_string(to) + R"(,"pu":)" + std::to_string(prev) + R"(,"b":)" + bids +
           R"(,"a":)" + asks + "}}";
}

// ---- 解析 ----

TEST(DepthParse, ExchangeInfoKeepsTradingPerpetualsOnly) {
    const std::string filters =
        R"("filters":[{"filterType":"PRICE_FILTER","tickSize":"0.10"},{"filterType":"LOT_SIZE","stepSize":"0.001"},{"filterType":"MIN_NOTIONAL","notional":"50"}])";
    const auto row = [&](const char* name, const char* type, const char* status) {
        return std::string(R"({"symbol":")") + name + R"(","contractType":")" + type +
               R"(","status":")" + status + R"(","pricePrecision":2,"quantityPrecision":3,)" +
               filters + "}";
    };
    const auto got = parse_exchange_info(R"({"symbols":[)" + row("AUSDT", "PERPETUAL", "TRADING") +
                                         "," + row("BUSDT", "PERPETUAL", "SETTLING") + "," +
                                         row("CUSDT", "TRADIFI_PERPETUAL", "TRADING") + "," +
                                         row("DUSDT_1", "CURRENT_QUARTER", "TRADING") + "]}");
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].symbol, "AUSDT");
    EXPECT_EQ(got[1].symbol, "CUSDT");
    EXPECT_EQ(got[0].tick, 10);
    EXPECT_EQ(got[0].lot, 1);
    EXPECT_EQ(got[0].min_notional, 50 * core::kMoneyOne);
    const auto again = parse_symbols_frame(symbols_frame(got));
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[1].symbol, "CUSDT");
    EXPECT_EQ(again[1].price_exp, 2);
    EXPECT_EQ(again[1].qty_exp, 3);
    EXPECT_EQ(again[1].tick, 10);

    EXPECT_THROW(parse_exchange_info("{}"), DepthError);
    EXPECT_THROW(
        parse_exchange_info(
            R"({"symbols":[{"symbol":"A","contractType":"PERPETUAL","status":"TRADING","pricePrecision":2,"quantityPrecision":3,"filters":[]}]})"),
        DepthError);
    EXPECT_THROW(parse_symbols_frame(R"({"symbols":[["A",2,3,0]]})"), DepthError);
}

TEST(DepthParse, BothJsonLibrariesAgree) {
    const Recording rec = load({fs::path(QUANT_MDBENCH_FIXTURES) / "depth.rec"});
    const auto instruments = parse_symbols_frame(rec.frames[0].bytes);
    DepthParser a(instruments), b(instruments, Json::Nlohmann);
    DepthFrame x, y;
    std::size_t updates = 0, snapshots = 0;
    for (std::size_t i = 1; i < rec.frames.size(); ++i) {
        a.parse(rec.frames[i].bytes, x);
        b.parse(rec.frames[i].bytes, y);
        ASSERT_EQ(x.kind, y.kind);
        ASSERT_EQ(x.symbol, y.symbol);
        ASSERT_EQ(x.last_id, y.last_id);
        ASSERT_EQ(x.bids, y.bids);
        ASSERT_EQ(x.asks, y.asks);
        if (x.kind == DepthFrame::Kind::Update) {
            ++updates;
            ASSERT_EQ(x.event_ms, y.event_ms);
            ASSERT_EQ(x.first_id, y.first_id);
            ASSERT_EQ(x.prev_id, y.prev_id);
        }
        snapshots += x.kind == DepthFrame::Kind::Snapshot;
    }
    EXPECT_GT(updates, 50u);
    EXPECT_EQ(snapshots, instruments.size());
    // 订阅的应答
    a.parse(R"({"result":null,"id":1})", x);
    b.parse(R"({"result":null,"id":1})", y);
    EXPECT_EQ(x.kind, DepthFrame::Kind::Other);
    EXPECT_EQ(y.kind, DepthFrame::Kind::Other);
}

TEST(DepthParse, BadFramesAreRejected) {
    for (const Json library : {Json::Simdjson, Json::Nlohmann}) {
        DepthParser p(two(), library);
        DepthFrame f;
        for (const std::string& text : {
                 std::string(""),
                 std::string("{}"),
                 std::string("[1]"),
                 update("NOPE", 1, 2, 0),
                 update("AAAUSDT", 1, 2, 0, R"([["-1.00","1"]])"),
                 update("AAAUSDT", 1, 2, 0, R"([["1.00","-1"]])"),
                 update("AAAUSDT", 1, 2, 0, R"([["1.001","1"]])"),
                 update("AAAUSDT", 1, 2, 0, R"([["1.00"]])"),
                 update("AAAUSDT", 1, 2, 0, R"([["1.00","1","1"]])"),
                 update("AAAUSDT", 1, 2, 0, R"([[1.00,1]])"),
                 std::string(R"({"snapshot":"AAAUSDT","data":{"bids":[],"asks":[]}})"),
             })
            EXPECT_THROW(p.parse(text, f), DepthError) << text;
    }
}

// ---- 盘口 ----

TEST(DepthBooks, FollowsTheOfficialAlignment) {
    using Books = DepthBooks<md::MapBook>;
    DepthParser p(two());
    Books books(two(), [](const auto&) { return md::MapBook{}; });
    DepthFrame f;
    const auto on = [&](const std::string& text) {
        p.parse(text, f);
        return f.kind == DepthFrame::Kind::Snapshot ? books.on_snapshot(f) : books.on_update(f);
    };
    using Applied = Books::Applied;
    EXPECT_EQ(on(update("AAAUSDT", 1, 5, 0, R"([["1.00","9"]])")), Applied::NeedSnapshot);
    EXPECT_EQ(on(update("AAAUSDT", 7, 12, 5, R"([["2.00","1"]])")), Applied::NeedSnapshot);
    EXPECT_FALSE(books.usable(0));
    on(R"({"snapshot":"AAAUSDT","data":{"lastUpdateId":10,"bids":[["1.50","2"]],"asks":[["3.00","4"]]}})");
    ASSERT_TRUE(books.usable(0));
    EXPECT_FALSE(books.usable(1)); // 另一个品种不受影响
    EXPECT_EQ(books.usable_count(), 1u);
    std::vector<md::Level> bids;
    books.book(0).top(Side::Buy, 10, bids);
    // 第一条比快照旧，不能用；第二条跨过快照编号，要用
    EXPECT_EQ(bids, (std::vector<md::Level>{{200, 1000}, {150, 2000}}));

    // 换连接时同一条来两遍
    EXPECT_EQ(on(update("AAAUSDT", 7, 12, 5, R"([["2.00","0"]])")), Applied::Duplicate);
    EXPECT_EQ(books.duplicates(), 1u);
    EXPECT_EQ(on(update("AAAUSDT", 13, 14, 12, R"([["2.00","0"]])")), Applied::Updated);
    books.book(0).top(Side::Buy, 10, bids);
    EXPECT_EQ(bids, (std::vector<md::Level>{{150, 2000}}));

    // 中间丢了一条
    EXPECT_EQ(on(update("AAAUSDT", 20, 21, 19)), Applied::NeedSnapshot);
    EXPECT_EQ(books.gaps(), 1u);
    EXPECT_FALSE(books.usable(0));
}

TEST(DepthBooks, OfflineBookNeedsAFreshUpdateBeforeItIsTrusted) {
    DepthParser p(two());
    DepthBooks<md::MapBook> books(two(), [](const auto&) { return md::MapBook{}; });
    DepthFrame f;
    const auto on = [&](const std::string& text) {
        p.parse(text, f);
        f.kind == DepthFrame::Kind::Snapshot ? books.on_snapshot(f) : books.on_update(f);
    };
    on(update("AAAUSDT", 1, 5, 0));
    on(R"({"snapshot":"AAAUSDT","data":{"lastUpdateId":3,"bids":[["1.50","2"]],"asks":[]}})");
    ASSERT_TRUE(books.usable(0));
    books.set_offline(0);
    EXPECT_FALSE(books.usable(0));
    on(update("AAAUSDT", 1, 5, 0, "[]", "[]", 4)); // 旧连接迟到的重复，证明不了什么
    EXPECT_FALSE(books.usable(0));
    on(update("AAAUSDT", 6, 8, 5)); // 正好接上
    EXPECT_TRUE(books.usable(0));
    EXPECT_EQ(books.gaps(), 0u);

    // 编号比手里的小、时间却更新：对方的编号重新开始了，不能当重复扔掉
    on(update("AAAUSDT", 1, 2, 0, "[]", "[]", 100));
    EXPECT_FALSE(books.usable(0));
    EXPECT_EQ(books.gaps(), 1u);
}

TEST(DepthBooks, UnacceptableLevelsResetTheBook) {
    const auto instruments = parse_symbols_frame(R"({"symbols":[["AAAUSDT",2,3,10]]})");
    DepthParser p(instruments);
    DepthBooks<md::LadderBook> books(instruments,
                                     [](const auto& in) { return md::LadderBook(in.tick); });
    DepthFrame f;
    p.parse(update("AAAUSDT", 1, 5, 0), f);
    books.on_update(f);
    p.parse(R"({"snapshot":"AAAUSDT","data":{"lastUpdateId":3,"bids":[["1.50","2"]],"asks":[]}})",
            f);
    books.on_snapshot(f);
    ASSERT_TRUE(books.usable(0));
    p.parse(update("AAAUSDT", 6, 7, 5, R"([["1.55","2"]])"), f); // 不是 0.10 的整数倍
    EXPECT_EQ(books.on_update(f), DepthBooks<md::LadderBook>::Applied::NeedSnapshot);
    EXPECT_EQ(books.rejected(), 1u);
    EXPECT_FALSE(books.usable(0));
}

// 三种结构、两种解析，最后的盘口都一样；复制出来的品种也各自对得上。
TEST(DepthReplay, EveryBookEndsUpTheSame) {
    const Recording rec = load({fs::path(QUANT_MDBENCH_FIXTURES) / "depth.rec"});
    const Report first = measure(rec, depth_pipeline(rec, {}), 1);
    EXPECT_EQ(first.failures, 0u) << first.first_error;
    EXPECT_NE(first.notes[0].find("最后同步着的 3 个"), std::string::npos) << first.notes[0];
    // 写死在这里：换个平台、改了解析，都看得出来
    EXPECT_EQ(first.digest, "f46cdadf3615a7ee4270a880309e6c736216fa79bce589cee3187ee4f8554f38");
    for (const BookKind book : {BookKind::Map, BookKind::Ladder})
        EXPECT_EQ(measure(rec, depth_pipeline(rec, {.book = book}), 1).digest, first.digest);
    EXPECT_EQ(measure(rec, depth_pipeline(rec, {.json = Json::Nlohmann}), 1).digest, first.digest);
    for (const Json json : {Json::Simdjson, Json::Nlohmann})
        EXPECT_EQ(measure(rec, depth_pipeline(rec, {.json = json, .parse_only = true}), 1).digest,
                  "c27e298fd333568659dc618525fc7a55fd2567aa82d635d46f851d335fae057b");

    const Recording many = clone_symbols(rec, 5);
    EXPECT_EQ(many.frames.size(), 1 + 5 * (rec.frames.size() - 1));
    const Report r = measure(many, depth_pipeline(many, {}), 1);
    EXPECT_EQ(r.failures, 0u) << r.first_error;
    EXPECT_NE(r.notes[0].find("最后同步着的 15 个"), std::string::npos) << r.notes[0];
    EXPECT_THROW(clone_symbols(rec, 0), std::invalid_argument);
}

// 摘要要管得住每一帧：改掉中间一档，后来这一档又变过，最后的盘口一样，摘要也要不同。
TEST(DepthReplay, TheDigestCoversEveryFrameNotJustTheFinalBooks) {
    const std::string table = R"({"symbols":[["AAAUSDT",2,3,1],["BBBUSDT",2,3,1]]})";
    const std::string snapshot =
        R"({"snapshot":"AAAUSDT","data":{"lastUpdateId":3,"bids":[["1.50","2"]],"asks":[["3.00","4"]]}})";
    const auto recording = [&](const char* middle, int prev = 5) {
        Recording rec;
        for (const std::string& text :
             {table, update("AAAUSDT", 1, 5, 0), snapshot, update("AAAUSDT", 6, 7, prev, middle),
              update("AAAUSDT", 8, 9, 7, R"([["1.40","0"]])"), std::string(R"({"result":null})")}) {
            auto& block = rec.storage.emplace_back(std::make_unique<char[]>(text.size()));
            std::ranges::copy(text, block.get());
            rec.frames.push_back({.recv_ts = 1, .conn = 1, .bytes = {block.get(), text.size()}});
        }
        return rec;
    };
    const auto digest = [](const Recording& rec, DepthOptions o) {
        const Report r = measure(rec, depth_pipeline(rec, o), 1);
        EXPECT_EQ(r.failures, 0u) << r.first_error;
        return r.digest;
    };
    for (const bool parse_only : {false, true}) {
        const DepthOptions o{.parse_only = parse_only};
        const std::string good = digest(recording(R"([["1.40","1.282"]])"), o);
        EXPECT_NE(good, digest(recording(R"([["1.40","9.282"]])"), o)); // 数量不同
        EXPECT_NE(good, digest(recording("[]"), o));                    // 少了一档
        Recording fewer = recording(R"([["1.40","1.282"]])");
        fewer.frames.pop_back(); // 少了一帧，而且是不碰盘口的那种
        EXPECT_NE(good, digest(fewer, o));
        for (const Json json : {Json::Simdjson, Json::Nlohmann})
            EXPECT_EQ(good, digest(recording(R"([["1.40","1.282"]])"),
                                   {.json = json, .parse_only = parse_only}));
    }
    // 编号也算：只解析时不核对编号，只能靠摘要看出来
    EXPECT_NE(digest(recording("[]"), {.parse_only = true}),
              digest(recording("[]", 4), {.parse_only = true}));
}

TEST(DepthReplay, KeepsOnlyTheFirstSeconds) {
    Recording rec = load({fs::path(QUANT_MDBENCH_FIXTURES) / "depth.rec"});
    const std::size_t all = rec.frames.size();
    const std::int64_t begin = rec.frames[0].recv_ts;
    keep_first(rec, INT64_MAX / 2 - begin);
    EXPECT_EQ(rec.frames.size(), all);
    keep_first(rec, 2'000'000'000);
    EXPECT_GT(rec.frames.size(), 1u);
    EXPECT_LT(rec.frames.size(), all);
    EXPECT_LE(rec.frames.back().recv_ts, begin + 2'000'000'000);
    std::size_t bytes = 0;
    for (const Frame& f : rec.frames)
        bytes += f.bytes.size();
    EXPECT_EQ(rec.bytes, bytes);
}

// ---- 录制文件 ----

TEST(DepthFile, StartsANewFileEveryHourAndNeverGoesBack) {
    const fs::path dir = test::temp_path("depth-file");
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string table = symbols_frame(two());
    constexpr std::int64_t kSec = 1'000'000'000, kHour = 3600 * kSec;
    constexpr std::int64_t kStart = 1'798'070'400 * kSec; // 2026-12-24 00:00:00 UTC
    {
        DepthFile f(dir, table);
        f.write(kStart + 5 * kSec, 1, "a");
        f.write(kStart + kHour - 1, 1, "b");
        f.write(kStart + kHour, 1, "c");
        f.write(kStart + kHour - kSec, 1, "d"); // 校时往回拨了一点，不回头写上一个文件
        f.write(kStart + 3 * kHour + 7 * kSec, 1, "e");
        f.sync();
    }
    std::vector<fs::path> files{fs::directory_iterator(dir), {}};
    std::ranges::sort(files);
    std::vector<std::string> names;
    for (const auto& f : files)
        names.push_back(f.filename());
    EXPECT_EQ(names,
              (std::vector<std::string>{"depth-20261224T000005.rec", "depth-20261224T010000.rec",
                                        "depth-20261224T030007.rec"}));
    // 每个文件开头都有品种表，单独一个文件也看得懂是哪些品种、小数位是多少
    std::vector<std::string> frames;
    for (const Frame& f : load(files).frames)
        frames.emplace_back(f.bytes);
    EXPECT_EQ(frames, (std::vector<std::string>{table, "a", "b", table, "c", "d", table, "e"}));
    fs::remove_all(dir);
}

TEST(DepthFile, FilesFromDifferentRecordingsCannotBeMixed) {
    const std::string one = symbols_frame(two());
    const std::string other = R"({"symbols":[["AAAUSDT",2,3,1],["CCCUSDT",2,3,1]]})";
    Recording rec;
    rec.frames = {{.recv_ts = 1, .conn = 0, .bytes = one}, {.recv_ts = 2, .conn = 0, .bytes = one}};
    EXPECT_NO_THROW(depth_pipeline(rec, {}));
    rec.frames[1].bytes = other;
    EXPECT_THROW(depth_pipeline(rec, {}), DepthError);
}

// ---- 联网部分，对着本机的假服务 ----

class DepthRecorderTest : public net::test::NetTest {
protected:
    void SetUp() override {
        dir = test::temp_path(testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override {
        recorder.reset();
        fs::remove_all(dir);
    }

    void start(std::vector<std::string> names) {
        server.emplace(io, std::move(names));
        config.rest = server->endpoint();
        config.stream = {.endpoint = server->endpoint(), .backoff_min = 10ms, .backoff_max = 10ms};
        config.out = dir;
        config.min_free_bytes = 0;
        config.warm = 20ms;
    }
    void record() { recorder = std::make_unique<DepthRecorder>(io, tls, config); }

    // 所有品种一直有变化，直到条件成立。
    template <class Pred> [[nodiscard]] bool trade_until(Pred pred) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            for (auto& [name, b] : server->books) {
                for (int i = 0; i < 3; ++i)
                    server->change(name);
                server->push(name);
            }
            io.restart();
            io.run_for(2ms);
            if (pred())
                return true;
        }
        return false;
    }
    [[nodiscard]] bool all_usable() const {
        return recorder->books() && recorder->stats().usable == server->books.size();
    }
    // 让推送的都到达，然后逐档比录制程序的盘口和假服务的真盘口。
    // usable：该有多少个品种是同步着的，默认全部。只比这些。
    void expect_books_match(std::optional<std::size_t> usable = {}) {
        for (auto& [name, b] : server->books)
            server->push(name);
        ASSERT_TRUE(run_until([&] {
            for (std::size_t i = 0; i < recorder->instruments().size(); ++i)
                if (recorder->books()->last_id(i) !=
                    server->books.at(recorder->instruments()[i].symbol).last_id)
                    return false;
            return true;
        }));
        ASSERT_EQ(recorder->stats().usable, usable.value_or(server->books.size()));
        for (std::size_t i = 0; i < recorder->instruments().size(); ++i) {
            const auto& real = server->books.at(recorder->instruments()[i].symbol).levels;
            const auto& mine = recorder->books()->book(i);
            if (!recorder->books()->usable(i))
                continue;
            for (const auto side : {Side::Buy, Side::Sell}) {
                std::vector<md::Level> a, b;
                real.top(side, 1000, a);
                mine.top(side, 1000, b);
                EXPECT_GT(a.size(), 5u);
                EXPECT_EQ(a, b);
            }
        }
    }

    fs::path dir;
    std::optional<FakeDepth> server;
    DepthRecorderConfig config;
    std::unique_ptr<DepthRecorder> recorder;
};

TEST_F(DepthRecorderTest, AlignsEverySymbolAndTheFileReplaysToTheSameBooks) {
    start({"AAAUSDT", "BBBUSDT", "\xe5\xb8\x81USDT"}); // 真的有代码是中文的品种
    config.streams_per_connection = 2;                 // 三个品种，两条连接
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable() && recorder->stats().frames > 200; }));
    expect_books_match();
    const DepthStats s = recorder->stats();
    EXPECT_EQ(s.connections, 2);
    EXPECT_EQ(s.open, 2);
    EXPECT_EQ(s.symbols, 3u); // 交割合约不算
    EXPECT_EQ(s.snapshots, 3u);
    EXPECT_EQ(s.gaps, 0u);
    EXPECT_EQ(s.bad_frames, 0u);
    std::vector<std::string> targets;
    for (const auto& session : server->sessions)
        targets.push_back(session->target);
    std::ranges::sort(targets);
    ASSERT_EQ(targets.size(), 2u);
    EXPECT_EQ(targets[0], "/public/stream?streams=%E5%B8%81usdt@depth@100ms");
    EXPECT_EQ(targets[1], "/public/stream?streams=aaausdt@depth@100ms/bbbusdt@depth@100ms");

    recorder->stop();
    std::vector<fs::path> files{fs::directory_iterator(dir), {}};
    ASSERT_EQ(files.size(), 1u);
    const Recording rec = load({files[0]});
    EXPECT_EQ(rec.tail_bytes, 0u);
    EXPECT_EQ(rec.frames.size(), 1 + s.frames + s.snapshots);
    const auto replay = depth_pipeline(rec, {})();
    std::vector<core::Msg> none;
    for (const Frame& f : rec.frames)
        ASSERT_TRUE(replay->feed(f, none)) << replay->error;
    Digest a, b;
    replay->finish(a);
    for (std::size_t i = 0; i < 3; ++i)
        for (const auto side : {Side::Buy, Side::Sell}) {
            std::vector<md::Level> levels;
            recorder->books()->book(i).top(side, 1000, levels);
            b.add(levels.data(), levels.size() * sizeof(md::Level));
        }
    EXPECT_EQ(a.hex(), b.hex());
}

TEST_F(DepthRecorderTest, ASnapshotOlderThanTheBufferIsFetchedAgain) {
    start({"AAAUSDT"});
    server->stale["AAAUSDT"] = server->snapshot("AAAUSDT"); // 比第一条推送还旧的快照
    for (int i = 0; i < 5; ++i)
        server->change("AAAUSDT");
    server->push("AAAUSDT");
    record();
    ASSERT_TRUE(trade_until([&] { return recorder->stats().snapshots_failed >= 2; }));
    EXPECT_FALSE(all_usable());
    server->stale.clear();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    expect_books_match();
}

// 冷门品种可能很久才来一条推送，不能等下一条推送来了才去重取。
TEST_F(DepthRecorderTest, AQuietSymbolIsRetriedWithoutWaitingForItsNextUpdate) {
    start({"AAAUSDT"});
    server->stale["AAAUSDT"] = server->snapshot("AAAUSDT");
    server->push("AAAUSDT", false);
    record();
    ASSERT_TRUE(run_until([&] { return !server->sessions.empty(); }));
    server->change("AAAUSDT");
    server->push("AAAUSDT"); // 只推这一条
    ASSERT_TRUE(run_until([&] { return recorder->stats().snapshots_failed >= 1; }));
    server->stale.clear();
    ASSERT_TRUE(run_until([&] { return all_usable(); }));
    expect_books_match();
}

TEST_F(DepthRecorderTest, ALostUpdateTriggersANewSnapshotForThatSymbolOnly) {
    start({"AAAUSDT", "BBBUSDT"});
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    ASSERT_EQ(server->count("limit=1000"), 2u);
    server->change("AAAUSDT");
    server->push("AAAUSDT", false); // 这一条没发出去
    server->change("AAAUSDT");
    server->push("AAAUSDT");
    ASSERT_TRUE(run_until([&] { return recorder->stats().gaps == 1; }));
    EXPECT_EQ(recorder->stats().usable, 1u); // 断了的那个马上不能用，另一个照常
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    EXPECT_EQ(server->count("AAAUSDT&limit=1000"), 2u);
    EXPECT_EQ(server->count("BBBUSDT&limit=1000"), 1u);
    expect_books_match();
}

TEST_F(DepthRecorderTest, SnapshotsQueueUpBehindTheWeightLimit) {
    start({"AAAUSDT", "BBBUSDT", "CCCUSDT", "DDDUSDT"});
    config.weight_per_minute = 160; // 一开始有 40，每秒回 2
    // 应答里不说已用多少，这样挡住它的只有自己的桶
    server->before = [&](const std::string&) {
        server->used_weight = 0;
        return std::nullopt;
    };
    const auto begin = std::chrono::steady_clock::now();
    record();
    // 品种信息用掉 1，第一份快照用掉 20，剩 19，第二份要等回到 20；第三份要再等 10 秒
    ASSERT_TRUE(trade_until([&] { return recorder->stats().usable == 1; }));
    EXPECT_EQ(recorder->stats().waiting, 3u);
    EXPECT_EQ(server->count("limit=1000"), 1u);
    ASSERT_TRUE(trade_until([&] { return recorder->stats().usable == 2; }));
    EXPECT_GE(std::chrono::steady_clock::now() - begin, 450ms);
    EXPECT_EQ(server->count("limit=1000"), 2u);
    EXPECT_EQ(recorder->stats().waiting, 2u);
    expect_books_match(2);
}

// 同一个 IP 上别的程序也在用权重。自己的桶还满着，应答里说快用完了，这一分钟里就不能再要快照。
TEST_F(DepthRecorderTest, WeightUsedByOthersHoldsSnapshotsUntilTheWindowEnds) {
    start({"AAAUSDT"});
    server->used_weight = 2'394; // 品种信息再加 1，剩 5，一份快照要 20
    // 币安按整分钟重置，程序里多算了 1 秒
    const auto window = [] { return (core::utc_now_ns() - 1'000'000'000) / 60'000'000'000; };
    std::int64_t told = 0, asked = 0;
    server->before = [&](const std::string& target) -> std::optional<FakeDepth::Reply> {
        (target.find("depth") == target.npos ? told : asked) = window();
        return std::nullopt;
    };
    record();
    ASSERT_TRUE(trade_until([&] { return asked != 0 || recorder->stats().frames > 100; }));
    // 一般到这里一份都没要过。正好跨过整分钟的话可以要，但只能在新的一分钟里
    EXPECT_TRUE(asked == 0 || asked > told);
    EXPECT_EQ(recorder->stats().waiting + server->count("limit=1000"), 1u);
}

// 排队的品种只留最新的一条增量。看不见它存了几条，但快照要是比这一条还旧，就该接不上；
// 全都存着的话，反而接得上。
TEST_F(DepthRecorderTest, ASymbolFarBackInTheQueueKeepsOnlyItsLatestUpdate) {
    // 前 12 个在一条连接上先排好队，最后一个前面就超过了 8 个，还轮不到它开始攒
    std::vector<std::string> names;
    for (char c = 'A'; c <= 'M'; ++c)
        names.push_back(std::string(3, c) + "USDT");
    const std::string last = names.back();
    start(names);
    config.streams_per_connection = 12;
    server->refuse_stream = [&](const std::string& target) {
        return FakeDepth::carries(target, last);
    };
    record();
    ASSERT_TRUE(run_until([&] { return recorder->stats().waiting >= 11; }));
    server->refuse_stream = nullptr;
    const auto seen = [&] { return recorder->books()->last_id(12); };
    ASSERT_TRUE(trade_until([&] { return seen() > 0; }));
    server->stale[last] = server->snapshot(last);
    const std::int64_t from = server->books.at(last).last_id;
    ASSERT_TRUE(trade_until([&] { return seen() > from; }));
    // 前面 12 个断线，不用排了，马上轮到它
    server->refuse_stream = [&](const std::string& target) {
        return !FakeDepth::carries(target, last);
    };
    server->kill_streams(names.front());
    ASSERT_TRUE(trade_until(
        [&] { return recorder->stats().snapshots_failed > 0 || recorder->books()->usable(12); }));
    EXPECT_FALSE(recorder->books()->usable(12));
    server->stale.clear();
    ASSERT_TRUE(trade_until([&] { return recorder->books()->usable(12); }));
}

// 推送断着的品种，取了快照也接不上，白花权重：跳过它，让后面的先来。
TEST_F(DepthRecorderTest, SymbolsWhoseStreamIsDownDoNotSpendWeight) {
    start({"AAAUSDT", "BBBUSDT", "CCCUSDT", "DDDUSDT"});
    config.streams_per_connection = 2;
    config.weight_per_minute = 2'400;
    // 不管哪条连接先连上，第一份快照要的都是它的前一个品种，后一个排在下一位。
    // 这时把这条连接断掉，不让它连回来
    std::string first;
    server->before = [&](const std::string& target) -> std::optional<FakeDepth::Reply> {
        if (first.empty() && target.find("limit=1000") != target.npos) {
            const std::size_t from = target.find("symbol=") + 7;
            first = target.substr(from, target.find('&') - from);
            server->kill_streams(first);
            server->refuse_stream = [&](const std::string& t) {
                return FakeDepth::carries(t, first);
            };
        }
        return std::nullopt;
    };
    record();
    // 另一条连接上的先对上了，断着的那个还一次都没去要过
    ASSERT_TRUE(trade_until([&] {
        const std::size_t other = first == "AAAUSDT" ? 2 : 0;
        const auto* b = recorder->books();
        return !first.empty() && (b->usable(other) || b->usable(other + 1));
    }));
    ASSERT_TRUE(first == "AAAUSDT" || first == "CCCUSDT") << first;
    EXPECT_EQ(server->count(first == "AAAUSDT" ? "BBBUSDT&limit=1000" : "DDDUSDT&limit=1000"), 0u);
    server->refuse_stream = nullptr;
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    expect_books_match();
}

// REST 回 500 之类：歇一秒再来，不能一直撞，也不能就此停住。
TEST_F(DepthRecorderTest, ServerErrorsWaitASecondAndTryAgain) {
    using Clock = std::chrono::steady_clock;
    start({"AAAUSDT"});
    std::vector<Clock::time_point> info, depth;
    server->before = [&](const std::string& target) -> std::optional<FakeDepth::Reply> {
        auto& times = target.find("depth") == target.npos ? info : depth;
        times.push_back(Clock::now());
        if (times.size() == 1) // 品种信息和快照，第一次都不行
            return FakeDepth::Reply{.status = 500};
        return std::nullopt;
    };
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    ASSERT_EQ(info.size(), 2u);
    ASSERT_EQ(depth.size(), 2u);
    EXPECT_GE(info[1] - info[0], 1s);
    EXPECT_GE(depth[1] - depth[0], 1s);
    EXPECT_EQ(recorder->stats().limited, 0u);
    expect_books_match();
}

// 磁盘每秒看一次，不是只在开始时看。用「目录没了」代替「满了」：两种都是在同一处看出来的。
TEST_F(DepthRecorderTest, TheDiskIsStillCheckedWhileRecording) {
    start({"AAAUSDT"});
    config.check_every = 5ms; // 顺带让每秒一次的检查也快起来
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    fs::remove_all(dir); // 文件还开着，照样写得进去
    EXPECT_NE(run_until_throw(), "");
}

TEST_F(DepthRecorderTest, ReconnectKeepsTheBookWhenNothingWasMissed) {
    start({"AAAUSDT"});
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    expect_books_match();
    server->kill_streams();
    ASSERT_TRUE(run_until([&] { return recorder->stats().disconnects == 1; }));
    EXPECT_FALSE(all_usable()); // 断着的时候不能信
    ASSERT_TRUE(run_until([&] { return server->sessions.size() == 1; }));
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    EXPECT_EQ(server->count("limit=1000"), 1u); // 接上了，没有再花权重
    expect_books_match();
}

TEST_F(DepthRecorderTest, ReconnectAfterMissingUpdatesFetchesANewSnapshot) {
    start({"AAAUSDT"});
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    server->kill_streams();
    ASSERT_TRUE(run_until([&] { return recorder->stats().disconnects == 1; }));
    server->change("AAAUSDT");
    server->push("AAAUSDT", false); // 断线期间推送的
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    EXPECT_EQ(recorder->stats().gaps, 1u);
    EXPECT_EQ(server->count("limit=1000"), 2u);
    expect_books_match();
}

TEST_F(DepthRecorderTest, TooManyRequestsWaitsAndBannedStops) {
    start({"AAAUSDT"});
    int refused = 0;
    server->before = [&](const std::string& target) -> std::optional<FakeDepth::Reply> {
        if (target.find("depth") == target.npos || refused > 0)
            return std::nullopt;
        ++refused;
        return FakeDepth::Reply{.status = 429, .headers = {{"Retry-After", "1"}}};
    };
    const auto begin = std::chrono::steady_clock::now();
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    EXPECT_GE(std::chrono::steady_clock::now() - begin, 1s);
    EXPECT_EQ(recorder->stats().limited, 1u);
    EXPECT_EQ(server->count("limit=1000"), 2u);
    expect_books_match();

    server->before = [](const std::string&) {
        return FakeDepth::Reply{.status = 418, .headers = {{"Retry-After", "120"}}};
    };
    server->change("AAAUSDT");
    server->push("AAAUSDT", false);
    server->change("AAAUSDT");
    server->push("AAAUSDT"); // 断序，去取快照
    EXPECT_NE(run_until_throw().find("418"), std::string::npos);
}

TEST_F(DepthRecorderTest, ChecksAgainstRestSpotAWrongBook) {
    start({"AAAUSDT", "BBBUSDT"});
    config.check_every = 5ms;
    record();
    ASSERT_TRUE(trade_until([&] { return recorder->stats().checks_ok >= 5; }));
    EXPECT_EQ(recorder->stats().checks_bad, 0u);
    EXPECT_GT(recorder->stats().checked_levels, 50u);
    // 让两边差一档。改的是 REST 那边：本地的盘口从外面改不到，对核对来说哪边错都一样
    server->before = [&](const std::string& target) -> std::optional<FakeDepth::Reply> {
        if (!target.ends_with("limit=10"))
            return std::nullopt;
        const std::size_t from = target.find("symbol=") + 7;
        auto body = nlohmann::json::parse(
            server->snapshot(target.substr(from, target.find('&') - from), 10));
        body["bids"][3][1] = "777.777";
        return FakeDepth::Reply{.body = body.dump()};
    };
    ASSERT_TRUE(trade_until([&] { return recorder->stats().checks_bad >= 1; }));
    EXPECT_NE(recorder->stats().last_problem.find("不一样"), std::string::npos);
}

// 推送是合并过的，REST 快照常常落在一条推送的中间。那条推送动过的价位没法比，不能报成不一致。
TEST_F(DepthRecorderTest, ChecksAllowForASnapshotInTheMiddleOfAnUpdate) {
    start({"AAAUSDT"});
    config.check_every = 5ms;
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    for (int round = 0; round < 30; ++round) {
        for (int i = 0; i < 5; ++i)
            server->change("AAAUSDT");
        // 等一次核对的请求在这批变化推出去之前到
        const std::size_t asked = server->requests.size();
        ASSERT_TRUE(run_until([&] { return server->requests.size() > asked; }));
        for (int i = 0; i < 5; ++i)
            server->change("AAAUSDT");
        const auto before = recorder->stats();
        server->push("AAAUSDT");
        ASSERT_TRUE(run_until([&] {
            const auto s = recorder->stats();
            return s.checks_ok + s.checks_bad > before.checks_ok + before.checks_bad;
        }));
    }
    EXPECT_EQ(recorder->stats().checks_bad, 0u) << recorder->stats().last_problem;
    EXPECT_GE(recorder->stats().checks_ok, 30u);
}

TEST_F(DepthRecorderTest, GarbageFramesAreCountedAndRecorded) {
    start({"AAAUSDT"});
    record();
    ASSERT_TRUE(trade_until([&] { return all_usable(); }));
    server->send_text("not json");
    ASSERT_TRUE(run_until([&] { return recorder->stats().bad_frames == 1; }));
    EXPECT_TRUE(all_usable());
}

TEST_F(DepthRecorderTest, RefusesToStartWithABadConfig) {
    start({"AAAUSDT"});
    config.out = dir / "missing";
    EXPECT_THROW(record(), std::invalid_argument);
    config.out = dir;
    config.weight_per_minute = 5000;
    EXPECT_THROW(record(), std::invalid_argument);
    config.weight_per_minute = 1200;
    config.min_free_bytes = INT64_MAX;
    EXPECT_THROW(record(), std::runtime_error); // 磁盘不够
    config.min_free_bytes = 0;
    config.symbols = {"NOPEUSDT"};
    record();
    EXPECT_THROW((void)run_until([] { return false; }), std::invalid_argument);
}

} // namespace
} // namespace quant::mdbench

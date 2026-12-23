#include "quant/core/recfile.hpp"

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

using namespace quant::core;
namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void spit(const fs::path& p, const std::string& bytes) {
    std::ofstream(p, std::ios::binary | std::ios::trunc) << bytes;
}

// 每种消息一条，每个字段的值都不同，字段错位就对不上。
// tests/data/test_recfile.py 里按字段名写了同一组值，两边要一起改。
const std::vector<Msg> kSamples{
    Bbo{101, 102, 103, 104, 105, 106, 107, 108},
    Kline{201, 202, 203, 204, 1, 205, 206, 207, 208, 209, 0.5, 210},
    Funding{301, 302, 303, 1, 304, 305, -306, 307},
    MdStatus{401, Venue::Hyperliquid, 402, MdStatus::State::Unavailable, 403},
    Exec{501, 502, 503,
         ExecReport{504, 505, 506, OrderStatus::Filled, RejectReason::BadQty, Side::Sell, true, 507,
                    508, -509}},
    NotFound{601, 602, 603, 604},
    AccountState{701, 702, 703, 704, 705, 706, 707, 708},
    PositionState{801, 802, 803, 804, -805, 806, 807},
    TargetWeight{901, 902, 903, 904, 905, -0.25},
    StrategyStatus{1001, 1002, StrategyStatus::State::Trapped},
    Tick{1101},
    AdminCmd{1201, AdminCmd::Kind::DisableStrategy, AdminCmd::Scope::Strategy, 1202, 1203},
    StrategyView{1301, 1302, 1303, 0.125},
};

std::string bytes_of(const Msg& m) {
    return std::visit(
        [](const auto& v) {
            return std::to_string(static_cast<int>(v.kType)) +
                   std::string(reinterpret_cast<const char*>(&v), sizeof v);
        },
        m);
}

class RecFile : public ::testing::Test {
protected:
    void SetUp() override {
        auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir = fs::temp_directory_path() /
              ("quant_recfile_" + std::to_string(::getpid()) + "_" + info->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
        file = dir / "a.rec";
    }
    void TearDown() override {
        if (!HasFailure()) // 失败时留着，方便比对
            fs::remove_all(dir);
    }
    void write_samples() {
        RecWriter w(file, RecKind::CoreInput, "abc123");
        for (const auto& m : kSamples)
            w.write(m);
    }
    std::vector<std::string> read_all() {
        RecReader r(file);
        std::vector<std::string> out;
        while (auto m = r.next())
            out.push_back(bytes_of(*m));
        return out;
    }

    fs::path dir, file;
};

TEST_F(RecFile, RoundTripsEveryMessageType) {
    ASSERT_EQ(kSamples.size(), std::variant_size_v<Msg>);
    write_samples();
    RecReader r(file);
    EXPECT_EQ(r.header().kind, RecKind::CoreInput);
    EXPECT_EQ(r.header().build_hash(), "abc123");
    for (std::size_t i = 0; i < kSamples.size(); ++i) {
        auto m = r.next();
        ASSERT_TRUE(m);
        EXPECT_EQ(m->index(), i); // 样例按 variant 的顺序排
        EXPECT_EQ(bytes_of(*m), bytes_of(kSamples[i]));
    }
    EXPECT_FALSE(r.next());
    EXPECT_EQ(r.offset(), r.size());
    EXPECT_THROW(r.next_raw(), std::logic_error);
}

TEST_F(RecFile, RoundTripsRawFrames) {
    const std::string hello = "{\"e\":1}", big(300'000, 'z'); // 比缓冲还大
    {
        RecWriter w(file, RecKind::Raw, "abc123");
        w.write_raw(11, 1, hello);
        w.write_raw(12, 2, {});
        w.write_raw(13, 3, big);
        EXPECT_THROW(w.write(Tick{1}), std::logic_error);
        EXPECT_THROW(w.write_raw(0, 0, {}), std::invalid_argument);
        EXPECT_THROW(w.write_raw(14, 4, std::vector<char>(kMaxRawFrame + 1)), std::length_error);
    }
    RecReader r(file);
    for (const auto& [ts, conn, text] :
         {std::tuple{11, 1u, hello}, std::tuple{12, 2u, std::string()}, std::tuple{13, 3u, big}}) {
        auto f = r.next_raw();
        ASSERT_TRUE(f);
        EXPECT_EQ(f->recv_ts, ts);
        EXPECT_EQ(f->conn, conn);
        EXPECT_TRUE(std::string(f->bytes.begin(), f->bytes.end()) == text);
    }
    EXPECT_FALSE(r.next_raw());
    EXPECT_THROW(r.next(), std::logic_error);
}

// 在每一个字节处截断：读的一方停在最后一条完整的；重新打开后接着写，前面的内容一个字节都不变。
TEST_F(RecFile, RecoversFromATornTailAtEveryByte) {
    write_samples();
    const std::string full = slurp(file);
    std::vector<std::size_t> ends{sizeof(RecHeader)}; // 每条记录结束的位置
    for (const auto& m : kSamples)
        ends.push_back(ends.back() + 8 + std::visit([](const auto& v) { return sizeof v; }, m));
    ASSERT_EQ(ends.back(), full.size());
    for (std::size_t cut = 0; cut <= full.size(); ++cut) {
        SCOPED_TRACE(cut);
        spit(file, full.substr(0, cut));
        std::size_t whole = 0; // 还剩几条完整的
        while (whole + 1 < ends.size() && ends[whole + 1] <= cut)
            ++whole;
        if (cut < sizeof(RecHeader)) {
            EXPECT_THROW(RecReader{file}, std::runtime_error);
        } else {
            RecReader r(file);
            std::size_t n = 0;
            while (r.next())
                ++n;
            ASSERT_EQ(n, whole);
            ASSERT_EQ(r.offset(), ends[whole]);
            ASSERT_FALSE(r.next()); // 停住以后再读还是空
        }
        {
            RecWriter w(file, RecKind::CoreInput, "abc123");
            w.write(Tick{777});
        }
        const std::string after = slurp(file);
        ASSERT_EQ(after.size(), ends[whole] + 16);
        ASSERT_TRUE(after.compare(0, ends[whole], full, 0, ends[whole]) == 0);
        ASSERT_EQ(read_all().size(), whole + 1);
    }
}

TEST_F(RecFile, RawFileRecoversFromATornTail) {
    {
        RecWriter(file, RecKind::Raw, "b").write_raw(1, 2, std::string("hello"));
    }
    const std::string full = slurp(file);
    for (std::size_t cut = sizeof(RecHeader); cut < full.size(); ++cut) {
        spit(file, full.substr(0, cut));
        EXPECT_FALSE(RecReader(file).next_raw());
        {
            RecWriter(file, RecKind::Raw, "b").write_raw(1, 2, std::string("hello"));
        }
        ASSERT_TRUE(slurp(file) == full);
    }
}

// 断电：文件长度已经变了，内容没落盘，末尾是一段 0。当作断尾，重启后要能接着写。
TEST_F(RecFile, ZerosAtTheEndAreATornTail) {
    write_samples();
    const std::string msgs = slurp(file);
    for (std::size_t zeros : {1, 8, 100, 4096}) {
        spit(file, msgs + std::string(zeros, '\0'));
        ASSERT_EQ(read_all().size(), kSamples.size());
        {
            RecWriter(file, RecKind::CoreInput, "abc123").write(Tick{777});
        }
        ASSERT_EQ(slurp(file).size(), msgs.size() + 16);
        ASSERT_EQ(read_all().size(), kSamples.size() + 1);
    }
    // 0 后面还有东西就不是断尾
    spit(file, msgs + std::string(100, '\0') + "x");
    EXPECT_THROW(read_all(), std::runtime_error);
    EXPECT_THROW(RecWriter(file, RecKind::CoreInput, "abc123"), std::runtime_error);

    fs::remove(file);
    {
        RecWriter w(file, RecKind::Raw, "b");
        w.write_raw(1, 2, std::string("hello"));
        w.write_raw(2, 0, {}); // 真的空帧要留着
    }
    const std::string raw = slurp(file);
    // 后两种：0 从下一条的头中间开始，长度和连接号已经写进去了
    for (const std::string& tail : {std::string(4, '\0'), std::string(4096, '\0'),
                                    std::string("\5\0\0\0", 4) + std::string(60, '\0'),
                                    std::string("\5\0\0\0\2\0\0\0", 8) + std::string(60, '\0')}) {
        spit(file, raw + tail);
        {
            RecReader r(file);
            ASSERT_TRUE(r.next_raw());
            ASSERT_TRUE(r.next_raw());
            ASSERT_FALSE(r.next_raw());
            ASSERT_EQ(r.offset(), raw.size());
        }
        {
            RecWriter(file, RecKind::Raw, "b");
        }
        ASSERT_TRUE(slurp(file) == raw);
    }
    spit(file, raw + std::string(64, '\0') + "x");
    EXPECT_THROW(RecWriter(file, RecKind::Raw, "b"), std::runtime_error);
}

// 用文件大小上限模拟磁盘满：写不进去要抛异常；腾出空间后接着写，一条不少、不重复、没有半条。
TEST_F(RecFile, WritesResumeAfterTheDiskWasFull) {
    struct Limit {
        rlimit old{};
        void (*handler)(int) = std::signal(SIGXFSZ, SIG_IGN); // 默认会杀掉进程
        explicit Limit(rlim_t bytes) {
            EXPECT_EQ(::getrlimit(RLIMIT_FSIZE, &old), 0);
            rlimit now = old;
            now.rlim_cur = bytes;
            EXPECT_EQ(::setrlimit(RLIMIT_FSIZE, &now), 0);
        }
        void lift() const { EXPECT_EQ(::setrlimit(RLIMIT_FSIZE, &old), 0); }
        ~Limit() {
            lift();
            std::signal(SIGXFSZ, handler);
        }
    };
    constexpr std::int64_t kCount = 20'000;
    int failures = 0;
    {
        RecWriter w(file, RecKind::CoreInput, "abc123");
        const Limit limit(100'000); // 正好卡在一条的中间
        for (std::int64_t i = 0; i < kCount;) {
            try {
                w.write(Tick{i});
                ++i;
            } catch (const std::runtime_error&) {
                if (++failures < 3)
                    continue;
                ASSERT_EQ(failures, 3); // 放开以后不该再失败
                EXPECT_THROW(w.flush(), std::runtime_error);
                RecReader r(file);
                while (r.next()) {
                }
                EXPECT_LT(r.offset(), r.size()); // 这时文件里确实有半条
                limit.lift();
            }
        }
        w.flush();
    }
    EXPECT_EQ(failures, 3);
    RecReader r(file);
    for (std::int64_t i = 0; i < kCount; ++i) {
        const auto m = r.next();
        ASSERT_TRUE(m);
        ASSERT_EQ(std::get<Tick>(*m).now_ns, i);
    }
    EXPECT_FALSE(r.next());
    EXPECT_EQ(r.offset(), r.size());
}

TEST_F(RecFile, RefusesToAppendToADifferentFile) {
    write_samples();
    const std::string before = slurp(file);
    EXPECT_THROW(RecWriter(file, RecKind::Market, "abc123"), std::runtime_error);
    EXPECT_THROW(RecWriter(file, RecKind::CoreInput, "other"), std::runtime_error);
    EXPECT_TRUE(slurp(file) == before);
    for (const char* other : {"hello", "a long text file that is certainly not a recording. It is "
                                       "longer than the header, which is 88 bytes."}) {
        spit(file, other);
        EXPECT_THROW(RecWriter(file, RecKind::CoreInput, "abc123"), std::runtime_error);
        EXPECT_EQ(slurp(file), other); // 不是我们的文件，一个字节都不动
    }
    EXPECT_THROW(RecWriter(dir / "b.rec", RecKind::Raw, std::string(65, 'x')),
                 std::invalid_argument);
    EXPECT_THROW(RecWriter(dir / "no" / "c.rec", RecKind::Raw, "x"), std::runtime_error);
}

TEST_F(RecFile, CorruptionIsAnErrorNotATail) {
    write_samples();
    const std::string full = slurp(file);
    constexpr std::size_t kFirst = sizeof(RecHeader), kExec = kFirst + 64 + 96 + 64 + 32;
    for (const auto& [at, value] : {std::pair<std::size_t, char>{kFirst, 57}, // 长度差 1
                                    {kFirst + 4, 99},                         // 不认识的类型
                                    {kFirst + 4, 2},                          // 类型和长度对不上
                                    {kFirst + 3, 0x7f},                       // 长度大得离谱
                                    {kExec + 8 + 39, 2}}) // is_maker 不是 0 或 1
    {
        std::string bad = full;
        bad[at] = value;
        spit(file, bad);
        EXPECT_THROW(read_all(), std::runtime_error) << at;
        // 坏文件不能接着写，更不能当成断尾截掉
        EXPECT_THROW(RecWriter(file, RecKind::CoreInput, "abc123"), std::runtime_error) << at;
        EXPECT_TRUE(slurp(file) == bad);
    }
    for (std::size_t at : {0, 4, 8, 12}) { // 魔数、格式、消息版本、种类
        std::string bad = full;
        bad[at] = 77;
        spit(file, bad);
        EXPECT_THROW(RecReader{file}, std::runtime_error) << at;
    }
}

// 随机改坏几个字节：要么抛异常，要么读出能读的，不能越界（asan 构建里查）。
TEST_F(RecFile, RandomDamageNeverReadsOutOfBounds) {
    write_samples();
    const std::string msgs = slurp(file);
    {
        RecWriter w(dir / "raw.rec", RecKind::Raw, "b");
        for (int i = 0; i < 20; ++i)
            w.write_raw(i + 1, 1, std::string(static_cast<std::size_t>(i), 'x'));
    }
    const std::string raw = slurp(dir / "raw.rec");
    std::mt19937 rng(9);
    int threw = 0;
    for (int round = 0; round < 4'000; ++round) {
        std::string bad = round % 2 == 0 ? msgs : raw;
        for (unsigned i = 0; i <= rng() % 3; ++i)
            bad[sizeof(RecHeader) + rng() % (bad.size() - sizeof(RecHeader))] =
                static_cast<char>(rng());
        bad.resize(bad.size() - rng() % 5);
        spit(file, bad);
        try {
            RecReader r(file);
            std::size_t sum = 0;
            if (round % 2 == 0)
                while (auto m = r.next())
                    sum += m->index();
            else
                while (auto f = r.next_raw())
                    for (char c : f->bytes)
                        sum += static_cast<unsigned char>(c);
            ASSERT_LE(r.offset(), bad.size());
            ASSERT_GE(sum + 1, 1u);
        } catch (const std::runtime_error&) {
            ++threw;
        }
    }
    EXPECT_GT(threw, 100);
}

TEST_F(RecFile, FlushMakesDataVisible) {
    RecWriter w(file, RecKind::CoreInput, "abc123");
    EXPECT_EQ(fs::file_size(file), sizeof(RecHeader)); // 文件头不等缓冲
    w.write(Tick{1});
    EXPECT_TRUE(read_all().empty()); // 还在缓冲里
    w.flush();
    EXPECT_EQ(read_all().size(), 1u);
    w.write(Tick{2});
    w.sync();
    EXPECT_EQ(read_all().size(), 2u);
    // 不调 flush，写多了也会自己落盘
    for (int i = 0; i < 10'000; ++i)
        w.write(Tick{i});
    EXPECT_GT(read_all().size(), 5'000u);
}

// ---- 和 Python 的互通 ----
// fixtures/recfile 是这里的 C++ 写出来、提交进仓库的，research/data/recfile.py 的测试读同一份。
// 改了格式或消息，这条会红：确认是有意改的，就把下面提示的新文件拷过去，再改 Python 那边。
TEST_F(RecFile, FixtureIsUpToDate) {
    {
        RecWriter w(dir / "msgs.rec", RecKind::CoreInput, "fixture");
        for (const auto& m : kSamples)
            w.write(m);
        w.write(Tick{1102}); // 同一种类型有两条
        RecWriter raw(dir / "raw.rec", RecKind::Raw, "fixture");
        raw.write_raw(1, 7, std::string("{\"a\":1}"));
        raw.write_raw(2, 8, {});
        raw.write_raw(3, 7, std::string("\x00\xff\n", 3));
    }
    for (const char* name : {"msgs.rec", "raw.rec"})
        EXPECT_TRUE(slurp(dir / name) == slurp(fs::path(QUANT_CORE_FIXTURES) / "recfile" / name))
            << "夹具和现在写出来的不同，新文件在 " << (dir / name);
}

} // namespace

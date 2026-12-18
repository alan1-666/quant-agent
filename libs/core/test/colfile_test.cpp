#include "quant/core/colfile.hpp"

#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <unistd.h>

using namespace quant::core;
namespace fs = std::filesystem;

class ColFile : public ::testing::Test {
protected:
    void SetUp() override {
        auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir = fs::temp_directory_path() /
              ("quant_colfile_" + std::to_string(::getpid()) + "_" + info->name());
        fs::remove_all(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    static std::string bytes(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    void write_sample() {
        DatasetWriter writer(dir);
        writer.add("open_time", std::span<const std::int64_t>(times));
        writer.add("close", std::span<const double>(closes));
        writer.finish();
    }

    fs::path dir;
    std::vector<std::int64_t> times{1, -2, 1'700'000'000'000'000'000};
    std::vector<double> closes{1.0, -0.5, 67123.1};
};

TEST_F(ColFile, RoundTripsValuesExactly) {
    write_sample();
    Dataset data(dir);
    EXPECT_EQ(data.rows(), 3u);
    EXPECT_TRUE(data.has("close"));
    EXPECT_FALSE(data.has("volume"));
    auto t = data.i64("open_time");
    auto c = data.f64("close");
    EXPECT_EQ(std::vector(t.begin(), t.end()), times);
    EXPECT_EQ(std::vector(c.begin(), c.end()), closes);
}

// 把磁盘上的字节钉死：Python 那边按同样的格式读写，谁改了格式这里会红。
TEST_F(ColFile, OnDiskFormatIsPinned) {
    write_sample();
    using namespace std::string_literals;
    EXPECT_EQ(bytes(dir / "open_time.bin").substr(0, 16),
              "\x01\x00\x00\x00\x00\x00\x00\x00\xfe\xff\xff\xff\xff\xff\xff\xff"s); // 1 和 -2，小端
    EXPECT_EQ(bytes(dir / "close.bin").substr(0, 8), "\x00\x00\x00\x00\x00\x00\xf0\x3f"s); // 1.0
    EXPECT_EQ(
        bytes(dir / "meta.json"),
        R"({"format":1,"rows":3,"columns":[{"name":"open_time","type":"i64"},{"name":"close","type":"f64"}]})"
        "\n");
}

TEST_F(ColFile, EmptyDatasetIsValid) {
    DatasetWriter writer(dir);
    writer.add("x", std::span<const double>());
    writer.finish();
    Dataset data(dir);
    EXPECT_EQ(data.rows(), 0u);
    EXPECT_TRUE(data.f64("x").empty());
}

TEST_F(ColFile, WriterRejectsBadInput) {
    DatasetWriter writer(dir);
    std::vector<double> two{1, 2}, three{1, 2, 3};
    writer.add("a", std::span<const double>(two));
    EXPECT_THROW(writer.add("b", std::span<const double>(three)), std::runtime_error); // 行数不一致
    EXPECT_THROW(writer.add("a", std::span<const double>(two)), std::runtime_error);   // 列名重复
    for (const char* bad : {"", "Close", "a b", "../x", "a/b", "a.b"})
        EXPECT_THROW(writer.add(bad, std::span<const double>(two)), std::runtime_error) << bad;
}

TEST_F(ColFile, UnfinishedDatasetCannotBeOpened) {
    DatasetWriter writer(dir);
    writer.add("a", std::span<const double>(closes));
    EXPECT_THROW(Dataset{dir}, std::runtime_error); // 没调 finish，没有 meta.json
    EXPECT_THROW(Dataset{dir / "nope"}, std::runtime_error);
}

TEST_F(ColFile, ReaderRejectsDamagedData) {
    write_sample();
    fs::resize_file(dir / "close.bin", 16); // 少了一行
    EXPECT_THROW(Dataset{dir}, std::runtime_error);

    write_sample();
    fs::remove(dir / "close.bin");
    EXPECT_THROW(Dataset{dir}, std::runtime_error);

    for (const char* meta :
         {"not json", R"({"format":2,"rows":0,"columns":[]})", R"({"format":1})",
          R"({"format":1,"rows":3,"columns":[{"name":"../open_time","type":"i64"}]})",
          R"({"format":1,"rows":3,"columns":[{"name":"open_time","type":"str"}]})"}) {
        write_sample();
        std::ofstream(dir / "meta.json") << meta;
        EXPECT_THROW(Dataset{dir}, std::runtime_error) << meta;
    }
}

TEST_F(ColFile, WrongTypeOrMissingColumnThrows) {
    write_sample();
    Dataset data(dir);
    EXPECT_THROW(data.f64("open_time"), std::runtime_error);
    EXPECT_THROW(data.i64("close"), std::runtime_error);
    EXPECT_THROW(data.i64("volume"), std::runtime_error);
}

TEST_F(ColFile, MoveTransfersTheMapping) {
    write_sample();
    Dataset a(dir);
    Dataset b(std::move(a));
    EXPECT_EQ(b.i64("open_time")[2], times[2]);
    Dataset c(dir);
    c = std::move(b);
    EXPECT_EQ(c.f64("close")[2], closes[2]);
    // 文件删掉后映射仍然有效，直到 Dataset 析构
    fs::remove_all(dir);
    EXPECT_EQ(c.i64("open_time")[0], 1);
}

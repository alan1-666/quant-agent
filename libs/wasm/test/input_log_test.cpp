#include "quant/wasm/input_log.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>
#include <wasmtime.hh>

#include "quant/wasm/strategy_module.hpp"

using namespace quant::wasm;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;

struct TempFile {
    fs::path path = fs::temp_directory_path() / ("quant_input_log_" + std::to_string(::getpid()));
    TempFile() { fs::remove(path); }
    ~TempFile() { fs::remove(path); }

    Bytes read() const {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    void write(std::span<const std::uint8_t> data) const {
        std::ofstream(path, std::ios::binary | std::ios::trunc)
            .write(reinterpret_cast<const char*>(data.data()),
                   static_cast<std::streamsize>(data.size()));
    }
};

Bytes bytes(const std::string& s) {
    return {s.begin(), s.end()};
}
const Bytes kWasm = bytes("不是真的 wasm，写入器只算它的哈希");

// 读出全部记录；重启标记是空的那条。
std::vector<Bytes> records(const fs::path& path, std::uint64_t* tail = nullptr) {
    InputLogReader r(path);
    std::vector<Bytes> out;
    while (r.next())
        out.emplace_back(r.input().begin(), r.input().end());
    if (tail)
        *tail = r.tail_bytes();
    return out;
}

template <class F> std::string error_of(F&& f) {
    try {
        f();
    } catch (const std::runtime_error& e) {
        return e.what();
    }
    return "";
}

#define EXPECT_CONTAINS(text, part)                                                                \
    EXPECT_NE((text).find(part), std::string::npos) << "实际是：" << (text)

} // namespace

// FIPS 180-4 附带的样例（"abc"）。
TEST(InputLog, Sha256MatchesTheStandardVector) {
    auto d = sha256(bytes("abc"));
    const std::uint8_t want[] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                 0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    EXPECT_EQ(std::memcmp(d.data(), want, sizeof(want)), 0);
}

TEST(InputLog, ReadsBackWhatWasWrittenAndMarksEveryStart) {
    TempFile f;
    {
        InputLogWriter w(f.path, 7, kWasm);
        w.append(bytes("第一条"));
        w.append(bytes("二"));
        EXPECT_THROW(w.append({}), std::runtime_error); // 空输入会被当成重启标记
    }
    {
        InputLogWriter w(f.path, 7, kWasm);
        EXPECT_EQ(w.dropped_tail(), 0u);
        w.append(bytes("第三条"));
    }
    InputLogReader r(f.path);
    EXPECT_EQ(r.header().strategy_id, 7u);
    EXPECT_EQ(r.header().abi_version, layout::kAbiVersion);
    EXPECT_EQ(r.header().wasm_sha256, sha256(kWasm));
    std::vector<Bytes> want = {{}, bytes("第一条"), bytes("二"), {}, bytes("第三条")};
    EXPECT_EQ(records(f.path), want);
}

// 每个字节都改一遍：没有一个位置改了之后还能安静地读完。
TEST(InputLog, AnyFlippedByteIsDetected) {
    TempFile f;
    {
        InputLogWriter w(f.path, 7, kWasm);
        w.append(bytes("一条输入"));
        w.append(bytes("又一条"));
    }
    const Bytes good = f.read();
    for (std::size_t i = 0; i < good.size(); ++i) {
        Bytes bad = good;
        bad[i] ^= 0x01;
        f.write(bad);
        EXPECT_THROW(records(f.path), std::runtime_error) << "第 " << i << " 个字节";
        EXPECT_THROW(InputLogWriter(f.path, 7, kWasm), std::runtime_error) << i;
        EXPECT_EQ(f.read(), bad) << "拒绝打开时不能动原来的内容";
    }
}

TEST(InputLog, ARemovedRecordBreaksTheChain) {
    TempFile f;
    {
        InputLogWriter w(f.path, 7, kWasm);
        for (const char* s : {"aaaa", "bbbb", "cccc"})
            w.append(bytes(s));
    }
    Bytes all = f.read();
    std::size_t one = 8 + 4 + 8, at = sizeof(InputLogHeader) + (8 + 0 + 8) + one; // 第二条输入
    all.erase(all.begin() + static_cast<std::ptrdiff_t>(at),
              all.begin() + static_cast<std::ptrdiff_t>(at + one));
    f.write(all);
    EXPECT_CONTAINS(error_of([&] { records(f.path); }), "校验不过");
}

// 在每个位置截断：要么认出是半条、之前的都在、重新打开能接着写，要么是半个文件头、重写。
TEST(InputLog, EveryPossibleHalfWrittenTailIsRecovered) {
    TempFile f;
    {
        InputLogWriter w(f.path, 7, kWasm);
        w.append(bytes("第一条"));
        w.append(bytes("第二条"));
    }
    const Bytes good = f.read();
    const std::vector<Bytes> full = records(f.path);
    for (std::size_t keep = 0; keep < good.size(); ++keep) {
        f.write(std::span(good).first(keep));
        std::vector<Bytes> before;
        std::uint64_t tail = 0;
        if (keep >= sizeof(InputLogHeader)) {
            before = records(f.path, &tail);
            ASSERT_LT(before.size(), full.size());
            EXPECT_TRUE(std::equal(before.begin(), before.end(), full.begin()));
        } else {
            EXPECT_CONTAINS(error_of([&] { records(f.path); }), "文件头不完整");
            tail = keep;
        }
        {
            InputLogWriter w(f.path, 7, kWasm);
            EXPECT_EQ(w.dropped_tail(), tail) << keep;
            w.append(bytes("重启之后"));
        }
        before.push_back({});
        before.push_back(bytes("重启之后"));
        EXPECT_EQ(records(f.path, &tail), before) << keep;
        EXPECT_EQ(tail, 0u);
    }
}

TEST(InputLog, RefusesAFileThatBelongsToSomethingElse) {
    TempFile f;
    {
        InputLogWriter w(f.path, 7, kWasm);
    }
    const Bytes good = f.read();
    EXPECT_CONTAINS(error_of([&] { InputLogWriter(f.path, 8, kWasm); }), "是策略 7 的");
    EXPECT_CONTAINS(error_of([&] { InputLogWriter(f.path, 7, bytes("别的")); }), "另一个 .wasm");
    EXPECT_EQ(f.read(), good);

    f.write(bytes("短的无关文件"));
    EXPECT_CONTAINS(error_of([&] { InputLogWriter(f.path, 7, kWasm); }), "不是策略输入日志");
    EXPECT_EQ(f.read(), bytes("短的无关文件"));
}

TEST(InputLog, OnlyOneWriterAtATime) {
    TempFile f;
    InputLogWriter w(f.path, 7, kWasm);
    EXPECT_CONTAINS(error_of([&] { InputLogWriter(f.path, 7, kWasm); }), "别的写入器");
}

// 会在第一次调用时死循环的模块：指令数用完报错，但输入已经在日志里。
TEST(InputLog, TheInputIsOnDiskBeforeTheModuleRuns) {
    TempFile f;
    auto wasm = wasmtime::wat2wasm(R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\07\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_on_bar") (param i32) (result i32) (loop $l br $l) unreachable)
        (func (export "qs_panic_buf") (result i32) i32.const 64)))")
                    .unwrap();
    StrategyModule m(wasm, {.fuel_per_call = 1'000'000});
    InputLogWriter log(f.path, 7, wasm);
    m.set_input_log(&log);
    layout::BarInput bar{7, 0, 0, 1, 1, 1, 1, 1, 0, 0};
    EXPECT_THROW(m.on_bar(60, {&bar, 1}), StrategyError);
    auto got = records(f.path);
    ASSERT_EQ(got.size(), 2u); // 重启标记，加上害死它的这一条
    EXPECT_EQ(got[1], Bytes(m.last_input().begin(), m.last_input().end()));
    EXPECT_EQ(got[1].size(), sizeof(layout::InputHeader) + sizeof(layout::BarInput));
    // 这个实例已经不能用了，再调不会往日志里添东西
    EXPECT_THROW(m.on_bar(120, {&bar, 1}), StrategyError);
    EXPECT_EQ(records(f.path).size(), 2u);
}

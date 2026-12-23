#pragma once

// 策略输入日志（架构文档 §4.3）：每次喂给策略模块的原始字节，按顺序追加到一个文件。
// 拿它和同一个 .wasm 就能把策略的每次输出逐位重算出来，对齐测试（§7.3）靠的就是这个。
//
//   文件头   56 字节，见 InputLogHeader
//   记录     u32 长度，u32 长度按位取反，输入字节，8 字节校验值
//
// 长度为 0 的记录是「重启标记」：从这里起是一个新的策略实例，之前攒的内部状态都没了。
// 真正的输入至少有 16 字节的头，不会和它混。每次打开写入器都先写一条，所以文件的第一条一定是它。
//
// 校验值是链式的：SHA-256(上一条的完整摘要，本条的长度和输入) 的前 8 字节，第一条接着文件头算。
// 所以改一个字节、删一条、换顺序都会被发现。它防的是损坏和手滑，不防存心伪造的人。
//
// 写到一半进程死了，文件末尾会剩下不完整的一条。读的时候把它单独报出来，不当成错误；
// 重新打开写入器时截掉它再接着写。完整的记录校验不过是另一回事，一律报错。

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

namespace quant::wasm {

using Sha256 = std::array<std::uint8_t, 32>;
Sha256 sha256(std::span<const std::uint8_t> data);

struct InputLogHeader {
    std::array<char, 8> magic{'Q', 'S', 'I', 'N', 'P', 'U', 'T', '\n'};
    std::uint32_t format = 1;
    std::uint32_t abi_version{};
    std::uint32_t strategy_id{};
    std::uint32_t reserved{};
    Sha256 wasm_sha256{};
};
static_assert(sizeof(InputLogHeader) == 56 && offsetof(InputLogHeader, strategy_id) == 16 &&
              offsetof(InputLogHeader, wasm_sha256) == 24);

// 顺序读。文件打不开、头不对、内容损坏都抛 std::runtime_error。
class InputLogReader {
public:
    explicit InputLogReader(const std::filesystem::path& path);

    const InputLogHeader& header() const { return header_; }

    // 读下一条完整的记录。没有了返回 false，这时 tail_bytes() 是末尾那半条的长度。
    bool next();
    bool is_boot() const { return input().empty(); }
    // 当前这一条的输入字节，下次 next() 之前有效。
    std::span<const std::uint8_t> input() const;

    std::uint64_t good_bytes() const { return good_; } // 到最近一条完整记录为止的长度
    std::uint64_t tail_bytes() const { return size_ - good_; }

private:
    friend class InputLogWriter;
    std::filesystem::path path_;
    std::ifstream in_;
    std::uint64_t size_ = 0, good_ = 0;
    InputLogHeader header_;
    Sha256 chain_{};
    std::vector<std::uint8_t> buf_; // 上一条的摘要、长度、输入、校验值，连着放，正好整段拿去算
};

// 追加写。一个写入器对应一个策略实例：实例重建了（重启、停用后再启用）就重新打开一个。
// 只在一个线程里用。每条一次 write 系统调用，不 fsync：进程崩溃不丢，断电可能丢最后几条。
class InputLogWriter {
public:
    // 文件不存在就新建；存在就从头核对一遍，截掉写了一半的尾巴，接着写。
    // 已有的文件是别的策略、别的 .wasm 或别的约定版本写的，或者内容损坏，抛 std::runtime_error。
    InputLogWriter(const std::filesystem::path& path, std::uint32_t strategy_id,
                   std::span<const std::uint8_t> wasm);
    ~InputLogWriter();
    InputLogWriter(const InputLogWriter&) = delete;
    InputLogWriter& operator=(const InputLogWriter&) = delete;

    // 写不进去抛 std::runtime_error，之后这个写入器就不能再用（末尾可能有半条）。
    void append(std::span<const std::uint8_t> input);

    // 打开时截掉的半条有多少字节，0 表示上次是完整收尾的。
    std::uint64_t dropped_tail() const { return dropped_; }

private:
    void record(std::span<const std::uint8_t> input);
    void write_all(const std::uint8_t* data, std::size_t size);

    std::filesystem::path path_;
    int fd_ = -1;
    bool broken_ = false;
    std::uint64_t dropped_ = 0;
    Sha256 chain_{};
    std::vector<std::uint8_t> buf_; // 布局和读取一侧相同
};

} // namespace quant::wasm

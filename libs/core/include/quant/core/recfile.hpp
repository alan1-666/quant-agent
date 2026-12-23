#pragma once

// 记录文件（架构文档 §2.2）：recorder 的归一化行情和原始帧、core 的输入日志，都用这一种格式。
// 只追加写、顺序读。Python 那边是 research/data/recfile.py，改格式要两边一起改。
//
//   文件头 88 字节：魔数 "QREC"、格式版本、kMsgVersion、种类（各 4 字节）、保留 8 字节、
//                  构建哈希（64 字节，后面补 0）
//   消息：  u32 长度、u16 类型号、u16 保留，然后是结构体的原始字节
//   原始帧：u32 长度、u32 连接号、i64 收到时间，然后是帧的原始字节
//   长度都只算头后面的部分。全部小端。
//
// 进程被杀时最后一条可能只写了一半；断电时末尾还可能是一段 0（长度变了，内容没落盘）。
// 两种都算断尾：读到那里就停，再次打开追加时先截掉。
// 其他任何对不上的地方（类型号不认识、长度不对）都是文件坏了，抛 std::runtime_error，不跳过。
//
// 没有校验和，所以断电时只有最后一次 sync 之前的内容有保证。之后的可能停在断尾，也可能认不出来：
// 一条记录的头落盘了、内容后半截是 0，会照样读出来；中间缺了一块，会当成文件坏了。

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "quant/core/msg.hpp"

namespace quant::core {

enum class RecKind : std::uint32_t {
    Market = 1,    // 归一化行情
    CoreInput = 2, // core 的输入日志，任意 Msg
    Raw = 3,       // 原始帧
};

struct RecHeader {
    std::uint32_t magic{};
    std::uint32_t format{};
    std::uint32_t msg_version{};
    RecKind kind{};
    std::uint64_t reserved{};
    char build[64]{};

    // 构建哈希最长 64 个字符，超过就抛 std::invalid_argument。
    static RecHeader make(RecKind kind, std::string_view build);
    std::string_view build_hash() const;
    friend bool operator==(const RecHeader&, const RecHeader&) = default;
};
static_assert(sizeof(RecHeader) == 88 && std::is_trivially_copyable_v<RecHeader>);

struct RawFrame {
    std::int64_t recv_ts{};
    std::uint32_t conn{};
    std::span<const char> bytes; // 指向映射的文件，RecReader 析构后失效
};

// 单条原始帧的上限。长度字段坏掉时，靠它认出来，而不是当成「后面还没写完」。
inline constexpr std::size_t kMaxRawFrame = 16u << 20;

class RecWriter {
public:
    // 文件不存在就新建。已存在就接着追加：先从头核对一遍，截掉写了一半的尾巴，前面的内容不动。
    // 已有文件的种类、版本、构建哈希有一项和现在的不同就抛异常，一个文件里不混两个构建的内容；
    // 所以调用方应当把构建哈希的前几位放进文件名。新建时会 fsync 一次文件头。
    RecWriter(std::filesystem::path path, RecKind kind, std::string_view build);
    // 把缓冲写出去。析构函数不能抛异常，这时写失败只能打到 stderr；在意的话先调 flush。
    ~RecWriter();
    RecWriter(const RecWriter&) = delete;
    RecWriter& operator=(const RecWriter&) = delete;

    // 写进缓冲，攒够 64 KB 才真正写一次。抛异常时这一条没有收下，缓冲里已有的还在，可以再试。
    void write(const Msg& msg);
    // recv_ts 必须是正数，否则抛 std::invalid_argument。
    void write_raw(std::int64_t recv_ts, std::uint32_t conn, std::span<const char> frame);

    void flush(); // 交给操作系统：进程崩溃不会丢，断电可能丢
    void sync();  // flush 再 fsync：断电也不丢

private:
    void append(const void* head, std::size_t head_size, const void* body, std::size_t body_size);
    void open_file(const RecHeader& header);
    void write_out();

    std::filesystem::path path_;
    RecKind kind_;
    int fd_ = -1;
    std::vector<char> buffer_;
};

class RecReader {
public:
    // 打开时的大小就是能读到的全部，之后追加的看不见。
    // 原始帧的格式和消息结构体无关，所以只有另外两种才要求 kMsgVersion 相同。
    explicit RecReader(const std::filesystem::path& path);
    ~RecReader();
    RecReader(const RecReader&) = delete;
    RecReader& operator=(const RecReader&) = delete;

    const RecHeader& header() const { return header_; }

    // 下一条；读完（或者只剩断尾）返回空。种类和文件对不上抛 std::logic_error。
    std::optional<Msg> next();
    std::optional<RawFrame> next_raw();

    // 已经读过的完整内容到哪个字节为止。读完之后，它小于 size() 就说明有断尾。
    std::size_t offset() const { return offset_; }
    std::size_t size() const { return size_; }

private:
    [[noreturn]] void corrupt(const std::string& what) const;

    std::filesystem::path path_;
    RecHeader header_;
    const char* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t offset_ = 0;
};

} // namespace quant::core

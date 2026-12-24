#include "quant/core/recfile.hpp"

#include "quant/core/build.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace quant::core {
namespace {

constexpr std::uint32_t kMagic = 0x43455251; // 小端写出来就是 "QREC"
constexpr std::uint32_t kFormat = 1;
constexpr std::size_t kFlushAt = 64 * 1024;

struct MsgHead {
    std::uint32_t len;
    std::uint16_t type;
    std::uint16_t reserved;
};
struct RawHead {
    std::uint32_t len;
    std::uint32_t conn;
    std::int64_t recv_ts;
};
static_assert(sizeof(MsgHead) == 8 && sizeof(RawHead) == 16);

[[noreturn]] void fail(const std::filesystem::path& path, const std::string& what) {
    throw std::runtime_error("记录文件 " + path.string() + "：" + what);
}
[[noreturn]] void fail_errno(const std::filesystem::path& path, const std::string& what) {
    fail(path, what + "：" + std::strerror(errno));
}

// 按整页释放。内核反正会补齐到整页，但 Linux 上的 tsan 只按给的字节数清自己的记录：文件小于
// 2 KB 时一点都不清，这段地址再被别的线程拿到就误报数据竞争。
void unmap(const char* data, std::size_t size) {
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    ::munmap(const_cast<char*>(data), (size + page - 1) / page * page);
}

template <class T> T load(const char* from) {
    T out;
    std::memcpy(&out, from, sizeof out);
    return out;
}

bool all_zero(const char* from, const char* to) {
    return std::all_of(from, to, [](char c) { return c == 0; });
}

// 类型号对应的结构体有多大；不认识就是 0。
template <class... T> std::size_t size_of(std::uint16_t type, const std::variant<T...>*) {
    std::size_t size = 0;
    ((static_cast<std::uint16_t>(T::kType) == type ? void(size = sizeof(T)) : void()), ...);
    return size;
}
template <class... T> void decode(std::uint16_t type, const char* from, std::variant<T...>& out) {
    ((static_cast<std::uint16_t>(T::kType) == type ? void(out = load<T>(from)) : void()), ...);
}

} // namespace

RecHeader RecHeader::make(RecKind kind, std::string_view build) {
    RecHeader h;
    if (build.size() > sizeof h.build || build.find('\0') != std::string_view::npos)
        throw std::invalid_argument("构建哈希不合法（最长 64 个字符）");
    h.magic = kMagic;
    h.format = kFormat;
    h.msg_version = kMsgVersion;
    h.kind = kind;
    std::copy(build.begin(), build.end(), h.build);
    return h;
}

std::string_view RecHeader::build_hash() const {
    return {build, ::strnlen(build, sizeof build)};
}

// ---- 写 ----

RecWriter::RecWriter(std::filesystem::path path, RecKind kind, std::string_view build)
    : path_(std::move(path)), kind_(kind) {
    const RecHeader header = RecHeader::make(kind, build);
    buffer_.reserve(kFlushAt * 2);
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0)
        fail_errno(path_, "打不开");
    try {
        open_file(header);
    } catch (...) {
        ::close(fd_); // 构造函数抛异常时不会调析构
        throw;
    }
}

void RecWriter::open_file(const RecHeader& header) {
    struct stat st{};
    if (::fstat(fd_, &st) != 0)
        fail_errno(path_, "读不到大小");
    const auto size = static_cast<std::size_t>(st.st_size);
    std::size_t keep = 0;
    if (size < sizeof header) {
        // 空文件，或者上次连文件头都没写完。只有内容确实是文件头的前半截才清掉重写，
        // 免得路径填错时毁掉别的文件。
        char existing[sizeof header];
        if (::pread(fd_, existing, size, 0) != static_cast<ssize_t>(size))
            fail_errno(path_, "读不出已有内容");
        // 哈希那段可能和这次的不同，所以只比到种类为止
        const std::size_t check = std::min(size, offsetof(RecHeader, kind));
        if (std::memcmp(existing, &header, check) != 0)
            fail(path_, "已经存在，但不是记录文件");
    } else {
        RecReader reader(path_);
        if (reader.header() != header)
            fail(path_, "已有内容的种类、版本或构建哈希和现在的不同，不能接着写（已有的构建是 " +
                            std::string(reader.header().build_hash()) + "）");
        if (kind_ == RecKind::Raw)
            while (reader.next_raw()) {
            }
        else
            while (reader.next()) {
            }
        keep = reader.offset();
    }
    if (keep < size && ::ftruncate(fd_, static_cast<off_t>(keep)) != 0)
        fail_errno(path_, "截不掉写了一半的尾巴");
    if (keep == 0) {
        append(&header, sizeof header, nullptr, 0);
        // 马上落到文件里，别的程序看到的文件就总有文件头。顺便落盘：文件头要是断电丢了，
        // 重启后这个文件会被当成「不是记录文件」，打不开
        sync();
    }
}

RecWriter::~RecWriter() {
    try {
        write_out();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "关闭时丢了 %zu 字节：%s\n", buffer_.size(), e.what());
    }
    ::close(fd_);
}

void RecWriter::write(const Msg& msg) {
    if (kind_ == RecKind::Raw)
        throw std::logic_error("原始帧文件里不能写消息");
    std::visit(
        [&]<class T>(const T& m) {
            const MsgHead head{sizeof(T), static_cast<std::uint16_t>(T::kType), 0};
            append(&head, sizeof head, &m, sizeof m);
        },
        msg);
}

void RecWriter::write_raw(std::int64_t recv_ts, std::uint32_t conn, std::span<const char> frame) {
    if (kind_ != RecKind::Raw)
        throw std::logic_error("消息文件里不能写原始帧");
    if (frame.size() > kMaxRawFrame)
        throw std::length_error("原始帧超过 16 MB");
    if (recv_ts <= 0) // 读的时候靠它把断电留下的一段 0 和真的空帧分开
        throw std::invalid_argument("原始帧的收到时间必须是正数");
    const RawHead head{static_cast<std::uint32_t>(frame.size()), conn, recv_ts};
    append(&head, sizeof head, frame.data(), frame.size());
}

void RecWriter::append(const void* head, std::size_t head_size, const void* body,
                       std::size_t body_size) {
    if (buffer_.size() >= kFlushAt)
        write_out(); // 先清缓冲再收新的：这里抛异常时，新的这条还没进来
    const auto* h = static_cast<const char*>(head);
    const auto* b = static_cast<const char*>(body);
    buffer_.insert(buffer_.end(), h, h + head_size);
    if (body_size > 0)
        buffer_.insert(buffer_.end(), b, b + body_size);
}

void RecWriter::write_out() {
    std::size_t done = 0;
    int error = 0;
    while (done < buffer_.size()) {
        const ssize_t n = ::write(fd_, buffer_.data() + done, buffer_.size() - done);
        if (n >= 0)
            done += static_cast<std::size_t>(n);
        else if (errno != EINTR) {
            error = errno;
            break;
        }
    }
    // 出错时只删掉已经写进去的：以后再试会从断开的地方接上，文件里不会多出半条或重复的
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(done));
    if (error != 0) {
        errno = error;
        fail_errno(path_, "写不进去");
    }
}

void RecWriter::flush() {
    write_out();
}

void RecWriter::sync() {
    write_out();
    if (::fsync(fd_) != 0)
        fail_errno(path_, "fsync 失败");
}

// ---- 读 ----

RecReader::RecReader(const std::filesystem::path& path) : path_(path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        fail_errno(path, "打不开");
    struct stat st{};
    const bool stat_ok = ::fstat(fd, &st) == 0;
    size_ = stat_ok ? static_cast<std::size_t>(st.st_size) : 0;
    void* data = nullptr;
    if (size_ >= sizeof header_)
        data = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (!stat_ok || data == MAP_FAILED)
        fail(path, "读不了");
    if (data == nullptr)
        fail(path, "连文件头都不完整");
    data_ = static_cast<const char*>(data);
    header_ = load<RecHeader>(data_);
    offset_ = sizeof header_;

    const char* problem = nullptr;
    if (header_.magic != kMagic)
        problem = "不是记录文件";
    else if (header_.format != kFormat)
        problem = "不认识的格式版本";
    else if (header_.kind != RecKind::Market && header_.kind != RecKind::CoreInput &&
             header_.kind != RecKind::Raw)
        problem = "不认识的文件种类";
    else if (header_.kind != RecKind::Raw && header_.msg_version != kMsgVersion)
        problem = "消息结构体的版本和现在的程序不同";
    if (problem != nullptr) {
        unmap(data_, size_);
        fail(path, problem);
    }
}

RecReader::~RecReader() {
    unmap(data_, size_);
}

void RecReader::corrupt(const std::string& what) const {
    fail(path_, "第 " + std::to_string(offset_) + " 字节处坏了：" + what);
}

std::optional<Msg> RecReader::next() {
    if (header_.kind == RecKind::Raw)
        throw std::logic_error("这是原始帧文件，要用 next_raw 读");
    const std::size_t left = size_ - offset_;
    if (left < sizeof(MsgHead))
        return std::nullopt;
    const auto head = load<MsgHead>(data_ + offset_);
    // 断电后，文件长度可能已经变了、内容却没落盘，末尾就是一段 0。这也是没写完，不是坏了
    if (head.len == 0 && all_zero(data_ + offset_, data_ + size_))
        return std::nullopt;
    Msg msg;
    if (head.len == 0 || head.len != size_of(head.type, &msg))
        corrupt("类型号 " + std::to_string(head.type) + "，长度 " + std::to_string(head.len));
    if (left - sizeof head < head.len)
        return std::nullopt; // 头没问题，内容不够长：最后一条只写了一半
    const char* body = data_ + offset_ + sizeof head;
    // bool 里只能是 0 或 1，别的值直接拷进结构体是未定义行为
    constexpr std::size_t kIsMaker = offsetof(Exec, report) + offsetof(ExecReport, is_maker);
    if (head.type == static_cast<std::uint16_t>(MsgType::Exec) &&
        static_cast<unsigned char>(body[kIsMaker]) > 1)
        corrupt("is_maker 不是 0 或 1");
    decode(head.type, body, msg);
    offset_ += sizeof head + head.len;
    return msg;
}

std::optional<RawFrame> RecReader::next_raw() {
    if (header_.kind != RecKind::Raw)
        throw std::logic_error("这是消息文件，要用 next 读");
    const std::size_t left = size_ - offset_;
    if (left < sizeof(RawHead))
        return std::nullopt;
    const auto head = load<RawHead>(data_ + offset_);
    if (head.len > kMaxRawFrame)
        corrupt("长度 " + std::to_string(head.len));
    if (head.recv_ts <= 0) {
        // 同上，末尾是一段 0。原始帧不对齐，0 可能从这个头的中间开始，所以只看收到时间往后的
        if (all_zero(data_ + offset_ + offsetof(RawHead, recv_ts), data_ + size_))
            return std::nullopt;
        corrupt("收到时间 " + std::to_string(head.recv_ts));
    }
    if (left - sizeof head < head.len)
        return std::nullopt;
    const RawFrame frame{head.recv_ts, head.conn, {data_ + offset_ + sizeof head, head.len}};
    offset_ += sizeof head + head.len;
    return frame;
}

} // namespace quant::core

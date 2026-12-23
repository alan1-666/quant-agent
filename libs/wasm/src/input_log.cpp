#include "quant/wasm/input_log.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/file.h>
#include <unistd.h>

#include "quant/wasm/abi.hpp"

namespace quant::wasm {
namespace {

constexpr std::size_t kDigest = sizeof(Sha256);
constexpr std::size_t kLengths = 8; // 长度和它的反码
constexpr std::size_t kCheck = 8;
constexpr std::size_t kInputAt = kDigest + kLengths;

[[noreturn]] void fail(const std::filesystem::path& path, const std::string& what) {
    throw std::runtime_error("策略输入日志 " + path.string() + "：" + what);
}
[[noreturn]] void fail_errno(const std::filesystem::path& path, const std::string& what) {
    fail(path, what + "：" + std::strerror(errno));
}

template <class T> std::span<const std::uint8_t> bytes_of(const T& value) {
    return {reinterpret_cast<const std::uint8_t*>(&value), sizeof(T)};
}

} // namespace

Sha256 sha256(std::span<const std::uint8_t> data) {
    Sha256 out;
    if (EVP_Digest(data.data(), data.size(), out.data(), nullptr, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("OpenSSL 算 SHA-256 失败");
    return out;
}

// ---- 读 ----

InputLogReader::InputLogReader(const std::filesystem::path& path)
    : path_(path), in_(path, std::ios::binary) {
    if (!in_)
        fail(path_, "打不开");
    size_ = std::filesystem::file_size(path_); // 后面再写进来的不管
    if (size_ < sizeof(header_))
        fail(path_, "文件头不完整");
    in_.read(reinterpret_cast<char*>(&header_), sizeof(header_));
    if (!in_)
        fail(path_, "读取失败");
    if (header_.magic != InputLogHeader{}.magic || header_.format != InputLogHeader{}.format)
        fail(path_, "不是策略输入日志，或者格式版本不认识");
    good_ = sizeof(header_);
    chain_ = sha256(bytes_of(header_));
}

std::span<const std::uint8_t> InputLogReader::input() const {
    if (buf_.empty())
        return {};
    return std::span(buf_).subspan(kInputAt, buf_.size() - kInputAt - kCheck);
}

bool InputLogReader::next() {
    if (tail_bytes() < kLengths)
        return false;
    std::uint32_t len[2];
    in_.read(reinterpret_cast<char*>(len), kLengths);
    if (!in_)
        fail(path_, "读取失败");
    // 长度坏了的话，后面的内容看起来会像「写了一半」，被整段丢掉。所以长度自己带一份核对。
    if (len[0] != ~len[1])
        fail(path_, "偏移 " + std::to_string(good_) + " 处的记录长度损坏");
    if (tail_bytes() - kLengths < std::uint64_t{len[0]} + kCheck)
        return false;
    buf_.resize(kInputAt + len[0] + kCheck);
    std::memcpy(buf_.data(), chain_.data(), kDigest);
    std::memcpy(buf_.data() + kDigest, len, kLengths);
    in_.read(reinterpret_cast<char*>(buf_.data()) + kInputAt, std::streamsize{len[0]} + kCheck);
    if (!in_)
        fail(path_, "读取失败");
    std::size_t covered = buf_.size() - kCheck;
    chain_ = sha256(std::span(buf_).first(covered));
    if (std::memcmp(chain_.data(), buf_.data() + covered, kCheck) != 0)
        fail(path_, "偏移 " + std::to_string(good_) + " 处的记录校验不过，内容被改过或损坏");
    good_ += kLengths + len[0] + kCheck;
    return true;
}

// ---- 写 ----

InputLogWriter::InputLogWriter(const std::filesystem::path& path, std::uint32_t strategy_id,
                               std::span<const std::uint8_t> wasm)
    : path_(path) {
    InputLogHeader header;
    header.abi_version = layout::kAbiVersion;
    header.strategy_id = strategy_id;
    header.wasm_sha256 = sha256(wasm);

    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0)
        fail_errno(path_, "打不开");
    try {
        // 两个写入器交替往里写，校验链就断了，整份日志作废。
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0)
            fail_errno(path_, "有别的写入器正开着它");

        std::uint64_t size = std::filesystem::file_size(path_), good = 0;
        if (size >= sizeof(header)) {
            InputLogReader old(path_);
            if (old.header().strategy_id != strategy_id)
                fail(path_, "是策略 " + std::to_string(old.header().strategy_id) +
                                " 的，不能接着写策略 " + std::to_string(strategy_id));
            if (old.header().wasm_sha256 != header.wasm_sha256)
                fail(path_, "是用另一个 .wasm 写的，不能接着写");
            if (old.header().abi_version != header.abi_version)
                fail(path_, "约定版本是 " + std::to_string(old.header().abi_version) + "，宿主是 " +
                                std::to_string(header.abi_version));
            while (old.next()) {
            }
            good = old.good_bytes();
            chain_ = old.chain_;
        } else if (size > 0) {
            // 刚建好、头只写了一半就死了，重写就行。但先确认它真的是半个头，别把别人的文件清空。
            char part[sizeof(header)];
            std::ifstream in(path_, std::ios::binary);
            in.read(part, static_cast<std::streamsize>(size));
            if (!in || std::memcmp(part, &header, size) != 0)
                fail(path_, "已经有内容，但不是策略输入日志");
        }
        dropped_ = size - good;
        if (dropped_ > 0 && ::ftruncate(fd_, static_cast<off_t>(good)) != 0)
            fail_errno(path_, "截掉写了一半的尾巴失败");
        if (good == 0) {
            write_all(bytes_of(header).data(), sizeof(header));
            chain_ = sha256(bytes_of(header));
        }
        record({}); // 重启标记
    } catch (...) {
        ::close(fd_);
        throw;
    }
}

InputLogWriter::~InputLogWriter() {
    ::close(fd_);
}

void InputLogWriter::append(std::span<const std::uint8_t> input) {
    if (input.empty() || input.size() > std::numeric_limits<std::uint32_t>::max())
        fail(path_, "输入长度不合理：" + std::to_string(input.size()));
    record(input);
}

void InputLogWriter::record(std::span<const std::uint8_t> input) {
    auto len = static_cast<std::uint32_t>(input.size());
    std::uint32_t lengths[2] = {len, ~len};
    buf_.resize(kInputAt + input.size() + kCheck);
    std::memcpy(buf_.data(), chain_.data(), kDigest);
    std::memcpy(buf_.data() + kDigest, lengths, kLengths);
    std::copy(input.begin(), input.end(), buf_.begin() + kInputAt);
    std::size_t covered = buf_.size() - kCheck;
    chain_ = sha256(std::span(buf_).first(covered));
    std::memcpy(buf_.data() + covered, chain_.data(), kCheck);
    write_all(buf_.data() + kDigest, buf_.size() - kDigest);
}

void InputLogWriter::write_all(const std::uint8_t* data, std::size_t size) {
    if (broken_)
        fail(path_, "上一次写入失败过，不能再写");
    broken_ = true; // 写完整了才恢复
    while (size > 0) {
        ssize_t n = ::write(fd_, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            fail_errno(path_, "写入失败");
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    broken_ = false;
}

} // namespace quant::wasm

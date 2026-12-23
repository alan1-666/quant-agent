#include "common.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "quant/core/clock.hpp"
#include "quant/wasm/input_log.hpp"

namespace quant::trader {

void log(const char* thread, const std::string& text) {
    const std::int64_t now = core::utc_now_ns();
    const auto sec = static_cast<std::time_t>(now / kSecondNs);
    std::tm tm{};
    ::gmtime_r(&sec, &tm);
    std::array<char, 32> when{};
    std::strftime(when.data(), when.size(), "%Y-%m-%dT%H:%M:%S", &tm);
    // 一次 fprintf 写一整行，几个线程的日志不会混在一行里
    std::fprintf(stderr, "%s.%03dZ [%s] %s\n", when.data(),
                 static_cast<int>(now % kSecondNs / 1'000'000), thread, text.c_str());
}

void fatal(const char* thread, const std::string& why) {
    log(thread, "致命错误：" + why);
    std::_Exit(3);
}

void Events::add(const char* thread, Event e) {
    log(thread, e.kind + " " + e.scope + " " + e.detail.dump());
    std::lock_guard lock(m_);
    list_.push_back(std::move(e));
}

void write_atomically(const std::string& path, const std::string& content) {
    const std::string tmp = path + ".tmp";
    auto fail = [&](const char* step) {
        throw std::runtime_error("写 " + path + " 失败（" + step + "）：" +
                                 std::system_category().message(errno));
    };
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        fail("open");
    for (std::size_t done = 0; done < content.size();) {
        ssize_t n = ::write(fd, content.data() + done, content.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ::close(fd);
            fail("write");
        }
        done += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        fail("fsync");
    }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0)
        fail("rename");
    // 改名本身也要落盘，否则断电后可能还是旧的
    const auto slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : path.substr(0, slash + 1);
    if (int d = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); d >= 0) {
        ::fsync(d);
        ::close(d);
    }
}

std::string read_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        throw std::runtime_error("打不开 " + path);
    // 长度从已经打开的这个文件上取。按路径再问一次，可能问到刚换上来的另一份
    const auto size = static_cast<std::streamoff>(in.tellg());
    std::string out(size > 0 ? static_cast<std::size_t>(size) : 0, '\0');
    in.seekg(0);
    if (size < 0 || !in.read(out.data(), size))
        throw std::runtime_error("读 " + path + " 失败");
    return out;
}

static std::string hash_of_self() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (::_NSGetExecutablePath(path.data(), &size) != 0)
        throw std::runtime_error("取不到程序自己的路径");
    path.resize(path.find('\0'));
#else
    const std::string path = "/proc/self/exe";
#endif
    const std::string bytes = read_all(path);
    const auto digest =
        wasm::sha256({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
    std::string hex;
    for (auto b : digest) {
        constexpr char kDigits[] = "0123456789abcdef";
        hex += kDigits[b >> 4];
        hex += kDigits[b & 15];
    }
    return hex;
}

std::string build_hash() {
    static const std::string hash = hash_of_self(); // 程序文件上百兆，只算一次
    return hash;
}

std::string scope_name(core::AdminCmd::Scope scope, std::uint32_t id) {
    using Scope = core::AdminCmd::Scope;
    switch (scope) {
    case Scope::All:
        break;
    case Scope::Venue:
        return "venue:" + std::string(core::to_string(static_cast<core::Venue>(id)));
    case Scope::Account:
        return "account:" + std::to_string(id);
    case Scope::Strategy:
        return "strategy:" + std::to_string(id);
    }
    return "all";
}

} // namespace quant::trader

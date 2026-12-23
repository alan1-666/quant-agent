#include "process.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "quant/core/clock.hpp"

namespace quant::app {

void log(const char* thread, const std::string& text) {
    const std::int64_t now = core::utc_now_ns();
    const auto sec = static_cast<std::time_t>(now / 1'000'000'000);
    std::tm tm{};
    ::gmtime_r(&sec, &tm);
    std::array<char, 32> when{};
    std::strftime(when.data(), when.size(), "%Y-%m-%dT%H:%M:%S", &tm);
    // 一次 fprintf 写一整行，几个线程的日志不会混在一行里
    std::fprintf(stderr, "%s.%03dZ [%s] %s\n", when.data(),
                 static_cast<int>(now % 1'000'000'000 / 1'000'000), thread, text.c_str());
}

void fatal(const char* thread, const std::string& why) {
    log(thread, "致命错误：" + why);
    std::_Exit(3);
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

bool notify_systemd(const std::string& state) {
    const char* path = std::getenv("NOTIFY_SOCKET");
    if (!path || !*path)
        return false;
    sockaddr_un to{};
    to.sun_family = AF_UNIX;
    const std::size_t len = std::strlen(path);
    if (len >= sizeof to.sun_path)
        return false;
    std::memcpy(to.sun_path, path, len);
    if (path[0] == '@') // Linux 的抽象地址，开头是一个 0 字节
        to.sun_path[0] = '\0';
    int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len);
    const ssize_t n =
        ::sendto(fd, state.data(), state.size(), 0, reinterpret_cast<const sockaddr*>(&to), size);
    ::close(fd);
    return n == static_cast<ssize_t>(state.size());
}

} // namespace quant::app

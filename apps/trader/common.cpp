#include "common.hpp"

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "quant/wasm/input_log.hpp"

namespace quant::trader {

void Events::add(const char* thread, Event e) {
    log(thread, e.kind + " " + e.scope + " " + e.detail.dump());
    std::lock_guard lock(m_);
    list_.push_back(std::move(e));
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

static void need_access(const std::string& path, int mode, const char* what) {
    if (::access(path.c_str(), mode) != 0)
        throw std::runtime_error(path + what + std::system_category().message(errno));
}

void need_writable_dir(const std::string& dir) {
    namespace fs = std::filesystem;
    fs::path p = fs::absolute(dir);
    while (!fs::exists(p) && p.has_relative_path())
        p = p.parent_path();
    if (!fs::is_directory(p))
        throw std::runtime_error(p.string() + " 不是目录");
    need_access(p.string(), W_OK | X_OK, " 写不进去：");
}

void need_writable_file(const std::string& path) {
    need_access(path, R_OK | W_OK, " 用不了：");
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

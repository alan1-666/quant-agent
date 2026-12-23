#pragma once

// 交易机上几个常驻进程（trader、risk_guard）共用的小东西：日志、退出、原子写文件、通知 systemd。

#include <string>

namespace quant::app {

// 一行日志写到 stderr，前面带线程名。只在冷路径上调。
void log(const char* thread, const std::string& text);

// 记日志并立刻退出进程（退出码 3），由 systemd 拉起，重启后按交易所的状态恢复。
// 不跑析构：走到这里时别的线程可能已经卡死，等它们收尾等于不退出。
[[noreturn]] void fatal(const char* thread, const std::string& why);

// 先写临时文件、落盘、再改名：任何时候断电，留下的要么是旧的一整份，要么是新的一整份。
// 写不成抛 std::runtime_error。
void write_atomically(const std::string& path, const std::string& content);
std::string read_all(const std::string& path); // 打不开抛 std::runtime_error

// 给 systemd 发一条状态（sd_notify 的协议就是往 NOTIFY_SOCKET 发一个 unix 数据报）。
// 不是 systemd 拉起来的就没有这个环境变量，什么都不做，返回 false。
bool notify_systemd(const std::string& state);

} // namespace quant::app

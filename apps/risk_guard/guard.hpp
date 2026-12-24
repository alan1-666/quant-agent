#pragma once

// 独立的风控守护：定时直接问交易所，越线就绕过 trader 撤单平仓，锁住，等人来解。
//
// 只有一个线程，每个账户一个协程，互不等待。定时核对另有协程，卡住了不耽误查账户。
// 不读 trader 的任何文件，也不链接它的代码。
//
//   查 ──越线两次──▶ 锁住（先存盘）──▶ 通知 trader 停机 ──▶ 撤单 ─▶ 看 ─▶ 平 ─▶ 看 … 直到空仓
//                                                             ▲                       │
//                                                             └── 锁着就每一轮都来一遍 ──┘
//
// 查不到只告警，不动手：交易所一时不通的时候，按猜的持仓平更危险。
//
// 命令（POST /cmd）：
//   {"cmd":"trip","scope":"account:<号>"|"all"}                    当作越线了，马上动手
//   {"cmd":"reset","scope":"account:<号>"|"all","token":"<口令>"}
//       解锁，参照点作废，从现在的权益重新算。出入金之后也用它。
//       正在平仓的话马上停手：回答 200 之后不会再发新的平仓单
//
// reset 要口令，因为本机上谁都连得到这个端口：trader 那个用户被攻破以后，只要不停地发 reset，
// 守护就永远攒不够连续两次越线。口令每次启动随机生成，写在 <state_dir>/reset_token，
// 只有守护自己和 root 读得到。trip 不要：多触发一次只会更安全。

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "config.hpp"
#include "local_http.hpp"
#include "quant/net/http_client.hpp"
#include "venue.hpp"

namespace quant::guard {

class Guard {
public:
    // venues 和 config.accounts 一一对应。dry_run：照常查，越线只写日志，不动手、不存盘、不开端口。
    // 端口占用、状态目录建不了，都抛。
    Guard(asio::io_context& io, asio::ssl::context& tls, Config config,
          std::vector<std::unique_ptr<Venue>> venues, Marks marks, bool dry_run = false);
    // io 停下来之后才能析构，之后也不能再跑这个 io。
    ~Guard();

    void start();
    std::uint16_t port() const;

private:
    friend class Account;

    bool save(); // 锁和参照点，还有口令。写不进去返回 false，之后每秒再试
    asio::awaitable<void> every_second();
    std::pair<unsigned, std::string> command(const std::string& body);
    std::string metrics() const;
    std::string state() const;

    asio::io_context& io_;
    Config config_;
    bool dry_run_;
    std::string path_;
    Marks marks_;
    std::string token_;
    bool token_saved_ = false, save_failing_ = false;
    std::int64_t start_ns_;
    net::HttpClient trader_;
    std::vector<std::unique_ptr<class Account>> accounts_;
    std::optional<app::LocalHttp> http_;
};

// 跑到 io 停下来。冒出来的异常都是没料到的：记日志，以退出码 3 退出，由 systemd
// 拉起来，锁还在盘上。
void run_or_exit(asio::io_context& io);

} // namespace quant::guard

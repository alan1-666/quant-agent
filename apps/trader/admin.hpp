#pragma once

// admin 线程：运维接口、监控指标、结果文件、熔断存盘、看门狗。慢的、碰磁盘的事都在这里，
// 核心线程只管往队列里放。
//
// HTTP 只听 127.0.0.1（SSH 隧道进来看）：
//   GET  /metrics   Prometheus 文本
//   GET  /state     JSON：账户、持仓、熔断
//   POST /cmd       {"cmd":"halt","scope":"strategy:3"}
//                   cmd：halt、reduce-only、flatten、resume、enable、disable
//                   scope：all、venue:<场所>、account:<号>、strategy:<号>
//
// 本机上的浏览器也能访问 127.0.0.1，所以要防恶意网页替人下命令：
//   Host 必须是本机的名字。防 DNS 重绑定：域名被改指到 127.0.0.1，但 Host 头还是那个域名。
//   POST 必须是 application/json，而且不能带 Origin。跨站的网页发这个类型要先发 OPTIONS 预检，
//   我们不回应，浏览器就不会真的发。

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "common.hpp"
#include "config.hpp"
#include "results.hpp"
#include "state.hpp"

namespace quant::trader {

class Admin {
public:
    struct Hooks {
        std::function<bool(CoreOut&)> next;                 // 取核心线程发来的下一条
        std::function<void(const core::AdminCmd&)> command; // 把运维命令发下去
        std::function<void(std::string&)> metrics;          // 追加别处的指标
        std::function<bool()> healthy;                      // 别的线程的心跳都新鲜
        Clock clock;
    };
    // 端口占用之类的问题在这里就抛，不等到线程里。
    Admin(const Config& config, std::int64_t boot_ns, std::string build, SavedState saved,
          Events& events, Hooks hooks);
    ~Admin();

    void start();
    // 停下来之前把剩下的结果和状态都写完。要在别的线程都停了之后调。
    void stop();

    std::uint16_t port() const;
    Heartbeat& heartbeat() { return beat_; }

private:
    struct Server;

    void tick();
    void drain();
    void take(const CoreOut& m);
    void save(bool force);
    std::string metrics_text() const;
    std::string state_text() const;
    // 状态码和正文
    std::pair<unsigned, std::string> command(const std::string& body);

    const Config& config_;
    std::int64_t boot_ns_;
    std::string build_;
    SavedState saved_, on_disk_;
    Events& events_;
    Hooks hooks_;
    Results results_;
    std::map<std::uint32_t, AccountView> accounts_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, PositionView> positions_;
    std::map<SavedState::LevelKey, risk::Circuits::Level> levels_;
    CoreStats stats_;
    std::uint64_t fills_ = 0;
    bool urgent_ = false; // 熔断、停用、成交有变化，马上存
    bool save_failing_ = false;
    std::int64_t next_save_mono_ = 0, next_watchdog_mono_ = 0;
    std::unique_ptr<Server> server_;
    Heartbeat beat_;
    std::thread thread_;
};

// 给 systemd 发一条状态（sd_notify 的协议就是往 NOTIFY_SOCKET 发一个 unix 数据报）。
// 不是 systemd 拉起来的就没有这个环境变量，什么都不做，返回 false。
bool notify_systemd(const std::string& state);

} // namespace quant::trader

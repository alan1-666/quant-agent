#pragma once

// 交易进程：把网关、策略线程、核心线程、录制线程、admin 线程用队列接起来（架构文档 §2）。
//
//   io-<场所> ──▶ core        Bbo、Funding、MdStatus、回报、快照
//             ──▶ strategy    1 分钟线、Funding。这一条不限长，见 common.hpp 的 Inbox
//             ──▶ recorder    全部行情；原始帧走字节环。满了丢掉并计数，其余的队列满了就退出进程
//   strategy  ──▶ core        目标仓位、加载 / 出错 / 下线
//   core      ──▶ strategy    持仓比例、「平完了」
//   core      ──▶ admin       账户、成交、权益、熔断
//   admin     ──▶ core、strategy   运维命令
//   core      ──▶ io-<场所>   Gateway::send
//
// 每条队列只有一个写的线程、一个读的线程。
//
// 延迟怎么量：消息里只有 UTC 时间，而校时会让 UTC 跳。所以 io 线程一收到网关给的消息，就同时看一眼
// 两个时钟，算出「这一帧收到时」单调时钟是多少，跟着消息在队列里走，后面全部用单调时钟相减。
// 只有「收到帧 → 入队」这一小段用的是 UTC 之差：两个时刻隔几微秒，碰上校时的机会极小。

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "admin.hpp"
#include "common.hpp"
#include "config.hpp"
#include "core_engine.hpp"
#include "gateway_factory.hpp"
#include "quant/core/byte_ring.hpp"
#include "quant/core/histogram.hpp"
#include "quant/venues/gateway.hpp"
#include "recorder.hpp"
#include "state.hpp"
#include "strategies.hpp"

namespace quant::trader {

class PaperGateway;

class Trader {
public:
    using Factory = std::function<std::unique_ptr<venues::Gateway>(
        const VenueSettings&, venues::MarketConfig, const std::vector<LiveAccount>&, Clock)>;
    // 配置、存盘有问题都在这里抛，一个线程都还没起。
    explicit Trader(Config config, Clock clock = {}, Factory factory = make_gateway);
    ~Trader();

    void start();
    // 干净退出：撤掉全部挂单，不平仓，写完日志和存盘。撤单最多等 5 秒。
    void stop();

    std::uint16_t admin_port() const { return admin_->port(); }
    std::int64_t boot_ns() const { return boot_ns_; }
    // 测试用：核心和策略线程把 now 为止的事都处理完了没有（网关已经发完的前提下）。
    bool settled(std::int64_t now) const;

private:
    struct Venue;
    static constexpr std::size_t kMarketQueue = 1 << 16, kSmallQueue = 1 << 12;

    void run_core();
    void run_strategy();
    void run_recorder();
    template <class F> void spawn(const char* name, int cpu, std::thread& t, F body);

    // 下面几个只在核心线程上用
    void process(const FromStrategy& in);
    void publish(const core::Msg& msg);
    void publish_accounts(std::int64_t now, bool all);
    void publish_fill(const core::Exec& e);
    void forget(std::uint64_t cl_id); // 这张单结束了
    void shut_down_orders();
    PaperGateway& gateway_of(std::uint32_t account);

    void write_metrics(std::string& out) const;
    bool healthy() const;

    Config config_;
    Clock clock_;
    std::int64_t boot_ns_;
    std::string build_;
    int lock_fd_ = -1;
    Events events_;
    std::vector<std::unique_ptr<Venue>> venues_;
    std::unique_ptr<Admin> admin_;
    std::unique_ptr<Recorder> recorder_;
    std::unique_ptr<Strategies> strategies_;

    Queue<FromStrategy, kSmallQueue> strategy_to_core_{"strategy→core"};
    Queue<core::Msg, kSmallQueue> core_to_strategy_{"core→strategy"};
    Queue<CoreOut, kMarketQueue> core_to_admin_{"core→admin"};
    Queue<core::AdminCmd, 64> admin_to_core_{"admin→core"}, admin_to_strategy_{"admin→strategy"};

    // 核心线程自己的
    SavedState saved_;
    std::unique_ptr<CoreEngine> engine_;
    std::unique_ptr<CoreLog> core_log_;
    std::uint32_t last_start_sec_ = 0;
    std::int64_t last_tick_ = 0, next_publish_ = 0, last_minute_ = 0;
    struct LiveOrder {
        std::uint64_t cl_id{};
        std::uint32_t account_id{};
    };
    std::vector<LiveOrder> live_orders_; // 发出去还没结束的单。每个品种最多一张，挨个找就行
    std::map<std::uint32_t, std::uint32_t> strategy_of_; // 账户 → 最近用它的策略
    std::map<std::pair<std::uint32_t, std::uint32_t>, double> sent_weights_;

    core::Histogram frame_to_core_, core_to_gateway_, exec_to_gateway_, bar_to_gateway_;
    Heartbeat core_beat_, strategy_beat_, recorder_beat_;
    std::atomic<bool> stop_core_{false}, stop_strategy_{false}, stop_recorder_{false};
    std::thread core_, strategy_, recorder_thread_;
    bool started_ = false, stopped_ = false;
};

} // namespace quant::trader

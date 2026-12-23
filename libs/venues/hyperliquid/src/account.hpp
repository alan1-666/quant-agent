#pragma once

// 一个账户的下单、回报和状态。每个账户一条私有 WebSocket、一个 REST 客户端、一份订单表，互不相干：
// orderUpdates 推送里没有写是哪个账户，混在一条连接上就分不清。

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "context.hpp"
#include "quant/net/ws_client.hpp"

namespace quant::venues::hyperliquid {

class AccountLink {
public:
    AccountLink(Context& ctx, const Account& account);
    void stop();
    void handle(const core::GatewayCmd& cmd);
    void tick(std::int64_t mono_ns);
    // 核对过、订阅好、断线期间的成交补完了，也没有撤不掉的单。
    bool ready() const { return verified_ && subscribed_ && synced_ && !cancel_all_overdue_; }

private:
    enum class Stage {
        Waiting,  // 还没发出去：在限频排队，或者在等死人开关设好
        InFlight, // 发出去了，等回答
        Open,     // 交易所认了
        Unknown,  // 不知道对方收没收到
        Done,     // 最终状态已经报给 core
    };
    struct Final {
        core::OrderStatus status{}; // Canceled 或 Rejected
        core::RejectReason reason{};
    };
    struct Order {
        core::OrderRequest req;
        Stage stage = Stage::Waiting;
        std::int64_t expires_ms{}; // 交易所在这之后不会再受理
        // 不晚于第一笔成交的时间，补成交时从这里找起。0：上一次运行的单，委托的内容还没查到。
        std::int64_t time_ms{};
        std::int64_t since_ns{}; // 收到命令的时间（单调钟）
        bool reported{};         // 发过回报了
        std::int64_t filled{};   // 已经报出去的成交
        // 交易所那边少掉的数量（委托 − 剩余），和知道这件事的时间（交易所的钟）。普通的单全是成交。
        // 只减仓的单不一定：持仓变小时，交易所会直接把剩余数量缩小。查实不是成交的记在 shrunk。
        std::int64_t gone{}, gone_ms{}, shrunk{};
        // 还没收到的成交，最多这么多
        std::int64_t missing() const { return gone - shrunk - filled; }
        std::optional<Final> final{}; // 已经结束，但成交可能还没收齐
        bool asked{};                 // core 在等查单的回答
        bool refreshing{};
        std::int64_t refresh_at{INT64_MAX}; // 到这个时间（单调钟）去查一次
        bool cancel{}, canceling{};
        std::int64_t cancel_at{};
    };

    void verify();
    void connect();
    void subscribe_pending();
    void on_frame(std::string_view frame);
    void resync();

    void on_new(const core::OrderRequest& req);
    void submit(std::uint64_t cl_id);
    void on_placed(std::uint64_t cl_id, const Result<ExchangeReply>& r);
    void on_cancel(const core::OrderRequest& req);
    void send_cancel(Order& o);
    void on_query(const core::OrderRequest& req);
    void refresh(Order& o);
    void fetch_fills(Order& o);
    void run_cancel_all();
    void run_snapshot();
    void arm_dead_man();
    void keep_dead_man(std::int64_t mono_ns);
    void check_quota();

    void on_update(const OrderUpdate& u);
    void on_fill(const Fill& f);
    void opened(Order& o);
    void finish(Order& o, Final final);
    void settle(Order& o);
    void done(Order& o);
    bool may_still_land(const Order& o) const;
    bool dead_man_ok() const;

    Order& add(const core::OrderRequest& req);
    Order* find(std::uint64_t cl_id);
    void emit(const core::ExecReport& report);
    void emit(const Order& o, core::OrderStatus status,
              core::RejectReason reason = core::RejectReason::None);
    void log(const std::string& text) const;

    Context& ctx_;
    const Account& account_;
    Client client_;
    AccountParser parser_;
    std::unique_ptr<net::WsClient> ws_;
    std::uint32_t conn_ = 0;        // 当前连接，0 是没连上
    std::set<std::string> pending_; // 还没确认的订阅
    std::int64_t ping_at_ = 0, subscribe_at_ = 0;

    bool verified_ = false, verifying_ = false, refused_ = false, subscribed_ = false,
         synced_ = false;
    std::int64_t verify_at_ = 0, resync_at_ = INT64_MAX;
    std::uint64_t sync_round_ = 0; // 重连之后，上一轮补查的结果作废
    const std::int64_t start_ms_;
    std::int64_t good_ms_; // 最近一次确认推送正常的时间

    // ponytail: 结束的单和见过的成交不清理，一张单几百字节，一天几千张也就几 MB。
    // 真跑到一天几十万张，再按时间清。
    std::map<std::uint64_t, Order> orders_;
    std::set<std::uint64_t> live_;                                          // 还没结束的
    std::set<std::tuple<std::int64_t, std::uint64_t, std::uint64_t>> seen_; // 时间、tid、oid

    bool cancel_all_ = false, canceling_all_ = false, cancel_all_again_ = false,
         cancel_all_overdue_ = false;
    std::int64_t cancel_all_since_ = 0, cancel_all_at_ = 0;
    int cancel_all_failures_ = 0;
    std::optional<std::int64_t> snapshot_id_;
    bool snapshotting_ = false;
    std::int64_t snapshot_at_ = 0;

    std::int64_t dead_man_ms_ = 0; // 交易所会在这个时间全撤，0 是没设
    bool dead_man_busy_ = false;
    bool dead_man_waived_ = false; // 交易所不让设，配置又允许没有它
    std::int64_t dead_man_at_ = 0;
    std::vector<std::uint64_t> waiting_; // 等死人开关设好再发的单

    std::int64_t actions_left_ = INT64_MAX, quota_at_ = 0;
};

} // namespace quant::venues::hyperliquid

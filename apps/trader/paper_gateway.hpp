#pragma once

// 模拟盘：包在任何一个网关外面。行情照常从里面那个来，模拟账户的命令在这里撮合，不往里传。
//
// 每个场所都包这一层，不管有没有模拟账户。命令要到真网关，账户号必须在 live 名单里；
// 名单是空的，就没有任何一条路能把单发出去。
//
// 撮合用 sim::Sim 的实时盘口模式，和回测共用下单检查、滑点、手续费、池子公式。和回测的差别：
//   主动单   回测在下一根 1 分钟线的开盘价成交；这里收到命令马上按当时的对手价成交。
//   挂单     回测看这一分钟的最高最低价有没有穿过；这里看对手价有没有穿过，更严：
//            最高价可能是别人吃单吃出来的，盘口未必真的到过那里。
//   池子     回测按上一分钟收盘的状态成交，并看这一分钟有没有越过保护价；这里按最近一次的价格。
//   资金费   回测按每分钟末的持仓结；这里按结算那一刻的持仓结，结算消息晚到也一样。
//            进程停着的时候错过的结算补不回来：网关启动时会补发历史费率，但那是给策略预热用的，
//            这里不记账。能发现，会记一条事件。
//   保证金   两边都不模拟强平，快照里的维持保证金和强平价填 0。
//
// 线程：撮合都在里面那个网关的 io 线程上做（靠 post），和行情同线程，不用加锁。
// 存盘：钱和持仓一变就写一次，先写盘再发回报。断电重启后接着用。挂单不存：重启的恢复流程本来就先撤单。

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "common.hpp"
#include "quant/sim/sim.hpp"
#include "quant/venues/gateway.hpp"

namespace quant::trader {

class PaperGateway final : public venues::Gateway, private venues::EventSink {
public:
    // instruments：这台机器在这个场所交易的品种。dir：存盘的目录，一个账户一个文件。
    // paper：模拟账户 → state.json 记着的、最近在用它的策略，0 是没有。早先的存盘没写钱是哪个策略
    // 的，就按它算。当成换过策略的话钱会重置，而亏损和回撤的参照点还是原来的，账户凭空就熔断了。
    // 存盘的内容读不懂，或者里面有这些品种之外的持仓，抛 std::runtime_error。
    PaperGateway(std::unique_ptr<venues::Gateway> inner, std::vector<core::Instrument> instruments,
                 const std::map<std::uint32_t, std::uint32_t>& paper, std::set<std::uint32_t> live,
                 std::string dir, Clock clock, Events& events);

    // 这个账户存在哪个文件里。
    static std::string path_of(const std::string& dir, std::uint32_t account_id) {
        return dir + "/paper-" + std::to_string(account_id) + ".json";
    }

    // 账户分给了哪个策略。换了策略就把钱重置成清单里的 capital：不然接着用上一个剩下的钱，现货的
    // 仓位会按剩下的算，权益也和同期的回测对不上。还有平不掉的零头就不重置，凭空抹掉持仓的话，
    // 核心线程对账会对不上。可以在任何线程上调，和 send 排在一起。
    void assign(std::uint32_t account, std::uint32_t strategy, Money capital);

    core::Venue venue() const override { return inner_->venue(); }
    void start(venues::EventSink& sink) override;
    void stop() override { inner_->stop(); }
    void send(const core::GatewayCmd& cmd) override;
    void post(std::function<void()> fn) override { inner_->post(std::move(fn)); }
    std::int64_t heartbeat_ns() const override { return inner_->heartbeat_ns(); }
    void write_metrics(std::string& out) const override { inner_->write_metrics(out); }

private:
    struct Funding {
        std::int64_t next_ns = 0;    // 下一次结算的时刻，来自预测值
        std::int64_t settled_ns = 0; // 已经结过的最近一次
        struct Due {
            std::int64_t position{}, since_ns{}; // 结算那一刻的持仓；从什么时候开始等结算消息
            bool told = false;                   // 等太久，已经报过了
        };
        std::map<std::int64_t, Due> held; // 到了点、还没等到结算消息的
    };
    struct Account {
        std::uint32_t id{};
        std::uint32_t strategy_id{}; // 钱是哪个策略的。0：还没有分给过谁
        sim::Sim sim;
        std::string path;
        std::map<std::uint32_t, Funding> funding;
        std::map<std::uint64_t, core::OrderRequest> open;
        std::unordered_map<std::uint64_t, core::ExecReport> done; // 已经结束的单的最终状态
    };

    void on_event(const core::Msg& msg) override;
    void on_raw(std::int64_t ts, std::uint32_t conn, std::span<const char> frame) override {
        sink_->on_raw(ts, conn, frame);
    }
    void handle(Account& a, const core::GatewayCmd& cmd);
    void snapshot(Account& a, std::int64_t request);
    void capture_funding(Account& a, std::int64_t now);
    void settle_funding(Account& a, const core::Funding& f);
    void deliver(Account& a, std::vector<core::ExecReport>& reports);
    void load(Account& a, std::uint32_t last_strategy);
    void save(const Account& a) const;

    // 命令走队列，投递出去的函数只带一个指针：把命令装进函数里，每条都要向系统要一次内存
    Queue<core::GatewayCmd, 1024> commands_{"core→paper"};
    std::unique_ptr<venues::Gateway> inner_;
    std::vector<core::Instrument> instruments_;
    std::set<std::uint32_t> live_;
    Clock clock_;
    Events& events_;
    venues::EventSink* sink_ = nullptr;
    std::map<std::uint32_t, Account> accounts_;
    std::set<std::uint32_t> marked_; // 这次启动以来收到过价格的品种
    std::int64_t venue_ns_ = 0;      // 最近一条行情里交易所的时间
};

} // namespace quant::trader

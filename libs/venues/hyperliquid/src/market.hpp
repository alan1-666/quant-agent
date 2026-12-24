#pragma once

// 行情：1 分钟线、盘口、资金费。
//
// 收盘的线只认 REST 的。原因：交易所不标「已收盘」，WebSocket 的 candle 又是合并的，一分钟里
// 最后几笔成交可能不推，下一分钟的第一条就来了。12-23 实测 BTC：最后一条推送 582 笔、收 46389，
// REST 是 585 笔、收 46387。拿最后一条推送当收盘线，策略看到的收盘价就和历史数据不一样。
//
// REST 给的也不一定收完了：查询的节点可能比推送慢。交易所的出块时间（bbo 带的）过了这一分钟的
// 结尾，只说明交易所走到了，不说明那个节点也走到了。所以看它的回答本身：
//   回答里后面还有更新的线 → 收完了。成交按时间排，那个节点已经处理到下一分钟的成交了。
//   没有更新的线，而推送里已经见过下一分钟的，或者这一分钟推送过更大的成交量 → 节点落后，
//     1 秒后再拉。推送在这里只当反证用。
//   两边都没有更新的线（下一分钟还没有成交）→ 等到过了收盘 3 秒才认。

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "context.hpp"
#include "quant/md/bar_sequence.hpp"
#include "quant/md/staleness.hpp"
#include "quant/net/ws_client.hpp"

namespace quant::venues::hyperliquid {

class Market {
public:
    explicit Market(Context& ctx);
    void stop();
    void tick(std::int64_t mono_ns);
    // 整个场所能不能用：行情连着，而且 accounts_ready。
    void update_venue(bool accounts_ready);

private:
    struct Instrument {
        const core::Instrument& info;
        md::BarSequence bars;
        bool fetching = false, first = true;
        std::int64_t fetch_at = 0; // 单调钟
        // 推送里见过的：开盘时间（毫秒）→ 当时的成交量。已经放出去的分钟就清掉。
        std::map<std::int64_t, std::int64_t> seen{};
        bool seen_from(std::int64_t open_ms) const { // 这一分钟，或者更后面的
            return !seen.empty() && seen.rbegin()->first >= open_ms;
        }
        std::int64_t last_close = 0;      // 最近放出的一根的收盘价
        core::Funding funding{};          // 最新的预测值
        core::Funding at_settlement{};    // 结算那一刻之前的最后一次
        std::int64_t next_funding_ms = 0; // 还没发过的最早一次结算（整点）
        bool funding_busy = false;
        bool funding_done = false; // 启动时的历史费率补完了，或者确定没有了，K 线不用再等
        std::int64_t funding_at = 0;
    };
    void load();
    void connect();
    void on_frame(std::uint32_t conn, std::int64_t recv_ts, std::string_view text);
    void fetch_bars(Instrument& i);
    void on_bars(Instrument& i, std::int64_t chain_ms, const std::vector<core::Kline>& got);
    void push(Instrument& i, core::Kline bar, std::int64_t chain_ms);
    std::int64_t quiet_ms(std::int64_t open_ms) const;
    void subscribe_pending();
    void fetch_funding(Instrument& i);
    Instrument& at(std::uint32_t id);
    void flush();
    void log(const std::string& text) const { ctx_.log("hyperliquid 行情：" + text); }

    Context& ctx_;
    Client client_;
    MarketParser parser_;
    std::unique_ptr<net::WsClient> ws_;
    std::uint32_t conn_ = 0;
    std::set<std::string> pending_; // 还没确认的订阅，例如 "bbo/BTC"
    std::int64_t conn_ms_ = 0;      // 这条连接订阅好的时候，交易所的时间
    std::int64_t ping_at_ = 0, load_at_ = 0, check_at_ = 0, subscribe_at_ = 0;
    bool loading_ = false, loaded_ = false, accounts_ready_ = false;
    std::int64_t live_funding_ms_; // 启动后的第一个整点。这之前的结算算历史，账户不记账
    std::int64_t started_mono_;    // 启动的时刻。按交易所的钟校过上面那个以后清零
    std::vector<Instrument> instruments_;
    md::Staleness staleness_;
    std::vector<core::MdStatus> status_;
};

} // namespace quant::venues::hyperliquid

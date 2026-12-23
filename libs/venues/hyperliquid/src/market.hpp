#pragma once

// 行情：1 分钟线、盘口、资金费。
//
// 收盘的线只认 REST 的，WebSocket 的 candle 只用来判断「这一分钟有没有成交」。原因：交易所不标
// 「已收盘」，推送又是合并的，一分钟里最后几笔成交可能不推，下一分钟的第一条就来了。
// 12-23 实测 BTC：最后一条推送 582 笔、收 46389，REST 是 585 笔、收 46387。
// 拿最后一条推送当收盘线，策略看到的收盘价就和历史数据不一样。
//
// 一分钟什么时候算过完：交易所的出块时间（bbo 带的）越过这一分钟的结尾 1 秒。
// 区块按时间顺序产生，之后不会再有属于这一分钟的成交；1 秒是留给查询节点赶上的。

#include <cstdint>
#include <memory>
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
        std::int64_t fetch_at = 0;     // 单调钟
        std::int64_t ws_open_ms = 0;   // 推送里见过的最新一根线的开盘时间
        std::int64_t last_close = 0;   // 最近放出的一根的收盘价
        core::Funding funding{};       // 最新的预测值
        core::Funding at_settlement{}; // 结算那一刻之前的最后一次
        std::int64_t next_funding_ms = 0;
        bool funding_busy = false;
        std::int64_t funding_at = 0;
    };
    void load();
    void connect();
    void on_frame(std::uint32_t conn, std::int64_t recv_ts, std::string_view text);
    void fetch_bars(Instrument& i);
    void on_bars(Instrument& i, std::int64_t chain_ms, const std::vector<core::Kline>& got);
    void push(Instrument& i, core::Kline bar, std::int64_t chain_ms);
    void fetch_funding(Instrument& i);
    Instrument& at(std::uint32_t id);
    void flush();
    void log(const std::string& text) const { ctx_.log("hyperliquid 行情：" + text); }

    Context& ctx_;
    Client client_;
    MarketParser parser_;
    std::unique_ptr<net::WsClient> ws_;
    std::uint32_t conn_ = 0;
    std::size_t acks_ = 0;
    std::int64_t conn_ms_ = 0; // 这条连接订阅好的时候，交易所的时间
    std::int64_t ping_at_ = 0, load_at_ = 0, check_at_ = 0;
    bool loading_ = false, loaded_ = false, accounts_ready_ = false;
    std::vector<Instrument> instruments_;
    md::Staleness staleness_;
    std::vector<core::MdStatus> status_;
};

} // namespace quant::venues::hyperliquid

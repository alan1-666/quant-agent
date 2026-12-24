#pragma once

// Hyperliquid 的 JSON 解析：WebSocket 帧和 REST
// 正文。只算不联网、不取时间，录下的原始帧可以直接喂。
//
// 数字在 JSON 里是十进制字符串，直接转成定点数，不经过浮点：
//   价格的小数位固定是 6 − szDecimals，数量是 szDecimals，和 refdata 里的 price_exp、qty_exp 相同。
//   交易所算出来的数（费率、均价、强平价）位数可能更多，四舍五入；
//   报价和订单的数位数多了就是错，拒绝。
//
// 出错的约定：缺字段、类型不对、数字不合理都抛 ParseError，不给一半的结果。

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"

namespace quant::venues::hyperliquid {

struct ParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline constexpr int kPerpPriceDecimals = 6; // 价格小数位 = 6 − szDecimals

// ---- 价格和数字的写法 ----

// 这个价格所在的最小变动：最多 5 位有效数字，但整数价格总是允许。raw 必须是正数。
std::int64_t price_tick(std::int64_t raw, int price_exp);
// 去掉末尾的 0，和官方 SDK 的 float_to_wire 一致："46368"、"0.001234"、"100"。
// 数字参与签名，多一个 0 对方算出来的哈希就不同。
std::string wire_number(std::int64_t raw, int exp);

// 我们的订单号 ↔ 交易所的 cloid（128 位）。高 64 位是固定的标记，用来认出哪些单是我们下的。
std::string cloid_of(std::uint64_t cl_id);
std::optional<std::uint64_t> cl_id_of(std::string_view cloid);

// ---- 行情帧 ----

struct MarketFrame {
    enum class Kind {
        Bbo,     // msg 是 core::Bbo
        Funding, // msg 是 core::Funding（预测值，settled = 0）
        // msg 是 core::Kline，还没收盘，不能直接交给策略。交易所不标「已收盘」，而且推送是合并的：
        // 12-23 实测，一分钟里最后几笔成交可能根本不推，下一分钟的第一条就来了。
        // 所以收盘的线只认 REST 的，见 src/market.hpp。
        Candle,
        Ack,   // 订阅确认，哪一个在 channel
        Pong,  // 应用层心跳的回答
        Empty, // 合法但没有内容：盘口有一边是空的
        Error, // 交易所说订阅有问题，原因在 error
    };
    Kind kind{};
    core::Msg msg{};
    // 可以确定交易所的时间已经到了这里（毫秒）：bbo 是出块时间，K 线是它的开盘时间；其余是 0。
    std::int64_t exch_ms{};
    std::string channel{}; // 例如 "bbo/BTC"
    std::string error{};
};

class MarketParser {
public:
    // 品种的 symbol 就是交易所的 coin。
    explicit MarketParser(std::vector<core::Instrument> instruments);
    ~MarketParser();
    // 没订阅过的品种也抛 ParseError。
    MarketFrame parse(std::int64_t recv_ts, std::string_view frame);

private:
    const core::Instrument& find(std::string_view coin) const;
    std::vector<core::Instrument> instruments_;
    struct Json;
    std::unique_ptr<Json> json_;
};

// ---- 账户 ----

struct Coin {
    std::uint32_t asset{}; // 在 universe 里的下标，下单用
    int sz_decimals{};
    bool delisted{};
};
using Universe = std::map<std::string, Coin, std::less<>>;

struct OrderInfo {
    std::string coin;
    std::uint64_t oid{}, cl_id{};
    core::Side side{};
    std::int64_t price{}, qty{}; // qty 是下单时的数量
    // 交易所那边还剩多少。qty − remaining 只对普通的单等于累计成交：只减仓的单，持仓变小时
    // 交易所会直接把剩余数量缩小，并没有成交（12-24 用主网公开数据核对过），所以只是上限。
    std::int64_t remaining{};
    std::int64_t time_ms{}; // 下单时间
    bool reduce_only{};     // 只有查单的回答里有，推送里没有
};
struct OrderUpdate {
    enum class State { Open, Filled, Canceled, Rejected };
    OrderInfo order;
    // Filled 只表示「成交后结束」：吃单只成交一部分时官方也报 filled，剩多少看 remaining。
    State state{};
    core::RejectReason reason{};
    std::string status; // 官方的原文，写日志用
    std::int64_t status_ms{};
};
struct Fill {
    std::string coin;
    std::uint64_t oid{}, tid{};
    std::optional<std::uint64_t> cl_id;
    bool foreign{}; // 带了 cloid，但不是我们的
    core::Side side{};
    bool maker{};
    std::int64_t price{}, qty{};
    core::Money fee{}; // 正数是付出
    bool fee_in_usdc = true;
    std::int64_t time_ms{};
};
struct Position {
    std::string coin;
    std::int64_t qty{}, entry_price{}, liq_price{}; // qty 带符号；没有强平价是 0
    core::Money unrealized{};
    // 网关不支持的原因：逐仓、不是单向、不在品种表里（这时不知道小数位，数量和价格都是 0）。
    // 不在解析时抛异常：守护进程要能看到权益，也要能平掉其余的。
    std::string problem{};
};
struct AccountSnapshot {
    std::int64_t time_ms{};
    core::Money equity{}, wallet{}, maint_margin{}; // 逐仓的维持保证金不在 maint_margin 里
    std::vector<Position> positions;
    std::string problem() const; // 第一个有问题的持仓的原因，没有就是空
};
struct Leverage {
    bool cross{};
    std::int64_t value{};
};
struct Role {
    std::string role;  // user、agent、vault、subAccount、missing
    std::string owner; // agent 归谁、子账户的主账户是谁；其余为空
};

struct PrivateFrame {
    enum class Kind { Orders, Fills, Ack, Pong, Error };
    Kind kind{};
    // 按收到的顺序，只有带我们编号的。手工下的单、仓位止盈止损不管：它们的数量可以是 0，状态也多
    // 出几种（例如 triggered），成交会从 fills 里来。
    std::vector<OrderUpdate> orders;
    std::vector<Fill> fills;
    bool snapshot{};     // 成交是订阅时给的旧数据
    std::string channel; // Ack 是哪个订阅，例如 "userFills"；Error 时是原因
};

// 下单、撤单请求的响应。
struct ExchangeReply {
    struct Status {
        enum class Kind { Success, Resting, Filled, Error };
        Kind kind{};
        std::uint64_t oid{};
        std::string total_sz; // Filled：一共成交了多少
        std::string error;
    };
    bool ok{};         // false：整个请求被拒，原因在 error
    std::string error; // 交易所的原文
    std::vector<Status> statuses;
};
core::RejectReason reject_reason(std::string_view error);

class AccountParser {
public:
    AccountParser();
    ~AccountParser();

    PrivateFrame frame(std::string_view text, const Universe& universe);
    Universe universe(std::string_view body);
    // 只查格式。最后一根往往还没收盘，由调用方判断。
    std::vector<core::Kline> candles(std::string_view body, const core::Instrument& instrument,
                                     std::int64_t recv_ts);
    std::vector<std::pair<std::int64_t, std::int64_t>> funding(std::string_view body); // 毫秒、费率
    AccountSnapshot account(std::string_view body, const Universe& universe);
    std::optional<OrderUpdate> order_status(std::string_view body, const Universe& universe);
    // asset、oid。现货和其他交易区的不要；看名字是主交易区的永续、品种表里却没有的
    // （多半是刚上架），名字放进 unknown，不能当作没有这张单。
    std::vector<std::pair<std::uint32_t, std::uint64_t>>
    open_orders(std::string_view body, const Universe& universe, std::string& unknown);
    // total 和 last_ms 是整页的条数和最后一笔的时间，把不归我们管的品种也算上，翻页用。
    std::vector<Fill> fills(std::string_view body, const Universe& universe, std::size_t& total,
                            std::int64_t& last_ms);
    // 买一、卖一。哪一边是空的，哪一边就是 0。
    std::pair<std::int64_t, std::int64_t> top_of_book(std::string_view body, int price_exp);
    Leverage leverage(std::string_view body);
    Role role(std::string_view body);
    std::string text(std::string_view body);
    std::int64_t actions_left(std::string_view body);
    ExchangeReply exchange(std::string_view body);

private:
    struct Json;
    std::unique_ptr<Json> json_;
};

} // namespace quant::venues::hyperliquid

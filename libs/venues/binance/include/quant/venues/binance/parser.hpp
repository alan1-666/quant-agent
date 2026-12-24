#pragma once

// 币安 U 本位永续的消息解析和签名。都是纯计算：不碰网络，不取时间。
//
// 行情帧走 FrameParser（simdjson，热路径），REST 应答和用户数据流走下面的 parse_* 函数。
// 内容不对一律抛 ParseError，不猜、不给默认值。报错信息里不带原文：里面可能有 listenKey。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"

namespace quant::venues::binance {

struct ParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 品种代码（BTCUSDT）→ 品种信息。
using Symbols = std::map<std::string, core::Instrument, std::less<>>;
Symbols index_symbols(std::span<const core::Instrument> instruments);

// 一帧行情 → 一条消息。组合流（外面包一层 stream、data）和单条流的格式都认。
class FrameParser {
public:
    explicit FrameParser(std::span<const core::Instrument> instruments);
    ~FrameParser();
    FrameParser(FrameParser&&) noexcept;

    // 是要用的行情就填好 out 并返回 true。没收盘的 K 线、订阅的应答返回 false。
    // 格式不对、价格不是正数、没登记过的品种，抛 ParseError。
    bool parse(std::string_view frame, std::int64_t recv_ts, core::Msg& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- REST 的公开数据 ----

// 按时间升序。backfill = 1，exch_ts = 0（这个接口不给时间）。
std::vector<core::Kline> parse_klines(std::string_view body, const core::Instrument& in,
                                      std::int64_t recv_ts);
// 资金费率一次要这么多条。再多就是另一个更紧的限额。
inline constexpr std::size_t kFundingPage = 200;
// 真正结算过的资金费率：settled = 1，next_ns 是那次结算的整点（币安给的时间会晚几毫秒）。
// 同一次结算有常规和特殊两种费率时加在一起。index 这个接口不给，填 0。
// 一页满了时，最后那次结算的两种费率可能被切在两页，所以不给它，下一页从它开始要。
std::vector<core::Funding> parse_funding_rates(std::string_view body, const core::Instrument& in,
                                               std::int64_t recv_ts);
std::int64_t parse_server_time_ms(std::string_view body);

// ---- 订单和账户 ----

struct OrderInfo {
    enum class State { Open, Filled, Canceled, Rejected };
    std::string symbol;
    std::uint32_t instrument_id{}; // 0：不在品种表里，这时价格和数量没法换算，都是 0
    std::uint64_t cl_id{};         // 0：不是我们下的单
    std::int64_t order_id{};       // 币安的编号，按品种递增
    core::Side side{};
    State state{};
    std::int64_t price{}, qty{}, executed{}; // raw；executed 是累计成交
    std::int64_t ts_ns{};
};

struct Trade {
    std::int64_t id{}; // 成交编号，一个品种内唯一
    std::int64_t order_id{};
    core::Side side{};
    std::int64_t price{}, qty{}; // raw
    core::Money fee{};
    bool fee_in_usdt = true; // false：手续费扣的是别的币（BNB），fee 没有意义
    bool is_maker{};
    std::int64_t ts_ns{};
};

struct Position {
    std::string symbol;
    std::uint32_t instrument_id{};                   // 0：不在品种表里，这时下面的数按 8 位小数给
    std::int64_t position{};                         // raw，带符号
    std::int64_t entry_price{}, liq_price{}, mark{}; // raw，四舍五入到品种的精度；没有就是 0
    core::Money notional{};                          // 带符号
};

struct AccountInfo {
    core::Money wallet{}, equity{}, maint_margin{};
};

// 用户数据流的一条事件。
struct UserEvent {
    enum class Kind {
        Order,            // 订单变了；有成交时 trade 有值
        SettingsChanged,  // 杠杆、保证金模式之类的账户设置变了
        ListenKeyExpired, // 这条流不会再有数据，要换新的 listenKey
        Other,
    };
    Kind kind = Kind::Other;
    OrderInfo order{};
    std::optional<Trade> trade{};
};

OrderInfo parse_order(std::string_view body, const Symbols& symbols);
std::vector<OrderInfo> parse_orders(std::string_view body, const Symbols& symbols);
std::vector<Trade> parse_trades(std::string_view body, const core::Instrument& in);
// 两个方向分开持仓（双向模式）的记录抛 ParseError：系统只认单向持仓。没有持仓的品种不返回。
std::vector<Position> parse_positions(std::string_view body, const Symbols& symbols);
AccountInfo parse_account(std::string_view body);
std::string parse_listen_key(std::string_view body);
UserEvent parse_user_event(std::string_view frame, const Symbols& symbols);

// ---- 订单号和签名 ----

// newClientOrderId：q 加上十进制的 cl_id。币安只允许 36 个以内的字母、数字和 . : / _ -。
std::string client_order_id(std::uint64_t cl_id);
// 反解。不是我们写出来的那种格式就返回 0。
std::uint64_t parse_client_order_id(std::string_view text);

// HMAC-SHA256，小写十六进制。
std::string sign(std::string_view secret, std::string_view payload);

} // namespace quant::venues::binance

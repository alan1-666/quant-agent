#pragma once

// 线程之间传递的消息（架构文档 §2）。全部定长、可平凡复制，按值放进队列，不做序列化。
//
// 两处会把结构体的字节原样写盘：core 的输入日志和 recorder 的记录文件。
// 记录文件要给 Python 读，所以布局用断言钉死、不留隐式填充；改任何一个字段都要同时改
// research/data/recfile.py，并把 kMsgVersion 加一。
//
// 时间一律是 UTC 纳秒。价格、数量是 raw 定点数，精度在品种信息里；金额是 Money（10^-8）。

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <variant>

#include "quant/core/fixed.hpp"
#include "quant/core/order.hpp"

namespace quant::core {

inline constexpr std::uint32_t kMsgVersion = 1;

enum class Venue : std::uint32_t { None = 0, BinanceUm = 1, Hyperliquid = 2, UniswapV3Arb = 3 };

// 和 Instrument::venue、数据目录用同一个名字。
constexpr std::string_view to_string(Venue v) {
    switch (v) {
    case Venue::BinanceUm:
        return "binance_um";
    case Venue::Hyperliquid:
        return "hyperliquid";
    case Venue::UniswapV3Arb:
        return "uniswap_v3_arb";
    case Venue::None:
        break;
    }
    return "none";
}
constexpr Venue venue_from(std::string_view name) {
    for (Venue v : {Venue::BinanceUm, Venue::Hyperliquid, Venue::UniswapV3Arb})
        if (to_string(v) == name)
            return v;
    return Venue::None;
}

// 写盘时每条记录的类型号。只增不改。
enum class MsgType : std::uint16_t {
    Bbo = 1,
    Kline = 2,
    Funding = 3,
    MdStatus = 4,
    Exec = 5,
    NotFound = 6,
    AccountState = 7,
    PositionState = 8,
    TargetWeight = 9,
    StrategyStatus = 10,
    Tick = 11,
    AdminCmd = 12,
    StrategyView = 13,
};

// ---- 行情：io → core、strategy、recorder ----

struct Bbo {
    static constexpr MsgType kType = MsgType::Bbo;
    std::int64_t exch_ts{}; // 交易所给的时间；没有就填 0
    std::int64_t recv_ts{}; // 本机收到的时间
    std::uint32_t instrument_id{};
    std::uint32_t reserved{};
    std::int64_t bid{}, bid_qty{}, ask{}, ask_qty{};
};

// 只有已收盘的 1 分钟线。
struct Kline {
    static constexpr MsgType kType = MsgType::Kline;
    std::int64_t exch_ts{}, recv_ts{};
    std::int64_t open_time_ns{};
    std::uint32_t instrument_id{};
    std::uint32_t backfill{}; // 1：断线后用 REST 补的
    std::int64_t open{}, high{}, low{}, close{};
    std::int64_t volume{};        // 数量 raw（基础币）
    double liquidity{};           // 只有池子有，意义同 sim::Bar
    std::int64_t gas_price_wei{}; // 只有池子有
};

// 标记价格和资金费率。
struct Funding {
    static constexpr MsgType kType = MsgType::Funding;
    std::int64_t exch_ts{}, recv_ts{};
    std::uint32_t instrument_id{};
    // 0：预测值，next_ns 是下一次结算的时刻。
    // 1：next_ns 这一刻刚结算，rate 是实际费率，mark 是结算用的标记价格（一定大于 0）。
    //    账户要记这笔钱。
    // 2：网关启动时补的历史，next_ns 那时结算过，rate 是实际费率。只给策略看，账户不能记：
    //    那时的持仓不知道，钱也早就进了账户余额。mark、index 可能是 0（场所没给）。
    std::uint32_t settled{};
    std::int64_t mark{}, index{};
    std::int64_t rate{}; // 10^-8
    std::int64_t next_ns{};
};

struct MdStatus {
    static constexpr MsgType kType = MsgType::MdStatus;
    enum class State : std::uint32_t {
        Ok = 0,
        Stale = 1,       // 行情陈旧：只许减仓
        Unavailable = 2, // 场所不可用（断线、维护、定序器停了）：不发任何单
    };
    std::int64_t recv_ts{};
    Venue venue{};
    std::uint32_t instrument_id{}; // 0 表示整个场所
    State state{};
    std::uint32_t reserved{};
};

// ---- 回报：io → core ----

struct Exec {
    static constexpr MsgType kType = MsgType::Exec;
    std::int64_t recv_ts{};
    std::uint32_t account_id{};
    std::uint32_t reserved{};
    ExecReport report;
};

// 查单的结果：交易所没有这张单。
struct NotFound {
    static constexpr MsgType kType = MsgType::NotFound;
    std::int64_t recv_ts{};
    std::uint64_t cl_id{};
    std::uint32_t account_id{};
    std::uint32_t instrument_id{};
};

// 账户快照：一条 AccountState，紧跟 n_positions 条 snapshot_id 相同的 PositionState。
// snapshot_id 等于那条 Snapshot 命令的 order.cl_id。
// 中间不会插进同一个账户的回报；没有列出的品种就是没有持仓。
struct AccountState {
    static constexpr MsgType kType = MsgType::AccountState;
    std::int64_t exch_ts{}, recv_ts{};
    std::int64_t snapshot_id{};
    std::uint32_t account_id{};
    std::uint32_t n_positions{};
    Money wallet{};       // 不含未实现盈亏
    Money equity{};       // 含未实现盈亏
    Money maint_margin{}; // 维持保证金；场所没有这个概念就填 0
};

struct PositionState {
    static constexpr MsgType kType = MsgType::PositionState;
    std::int64_t recv_ts{};
    std::int64_t snapshot_id{};
    std::uint32_t account_id{};
    std::uint32_t instrument_id{};
    std::int64_t position{};    // raw，带符号
    std::int64_t entry_price{}; // raw
    std::int64_t liq_price{};   // raw，没有就填 0
};

// ---- strategy → core ----

// 一次策略输出拆成 n 条，index 从 0 到 n-1，连续发出；core 收齐才生效。
struct TargetWeight {
    static constexpr MsgType kType = MsgType::TargetWeight;
    std::int64_t bar_close_ns{};
    std::uint32_t strategy_id{};
    std::uint32_t instrument_id{};
    std::uint32_t index{}, n{};
    double weight{};
};

struct StrategyStatus {
    static constexpr MsgType kType = MsgType::StrategyStatus;
    enum class State : std::uint32_t { Loaded = 0, Trapped = 1, Unloaded = 2 };
    std::int64_t ts{};
    std::uint32_t strategy_id{};
    State state{};
};

// ---- core 自己 ----

struct Tick {
    static constexpr MsgType kType = MsgType::Tick;
    std::int64_t now_ns{};
};

// ---- admin → core、strategy ----

struct AdminCmd {
    static constexpr MsgType kType = MsgType::AdminCmd;
    enum class Kind : std::uint32_t {
        Halt = 0,
        ReduceOnly = 1,
        Flatten = 2,
        Resume = 3,
        EnableStrategy = 4,
        DisableStrategy = 5,
    };
    enum class Scope : std::uint32_t { All = 0, Venue = 1, Account = 2, Strategy = 3 };
    std::int64_t ts{};
    Kind kind{};
    Scope scope{};
    std::uint32_t scope_id{}; // 场所号、账户号或策略号；All 时为 0
    std::uint32_t reserved{};
};

// ---- core → strategy ----

struct StrategyView {
    static constexpr MsgType kType = MsgType::StrategyView;
    std::int64_t ts{};
    std::uint32_t strategy_id{};
    std::uint32_t instrument_id{};
    double position_weight{}; // 当前持仓占「资金 × 杠杆」的比例
};

// ---- core → io ----

struct GatewayCmd {
    enum class Kind : std::uint32_t {
        New = 0,
        Cancel = 1,    // 只用 order.cl_id 和 order.instrument_id
        CancelAll = 2, // 撤掉这个账户的全部挂单；撤完后对每张单照常发 Canceled 回报
        Query = 3,     // 查一张单：回 Exec 或 NotFound
        // 拉账户快照：回 AccountState 加 PositionState。order.cl_id 是这次请求的编号，
        // 回的每一条都原样填进 snapshot_id，不然分不清是哪次请求的回答。
        Snapshot = 4,
    };
    std::int64_t sent_ns{};
    Kind kind{};
    std::uint32_t account_id{};
    OrderRequest order;
};

// 队列里放的就是这个。一条队列只会出现其中几种。
using Msg = std::variant<Bbo, Kline, Funding, MdStatus, Exec, NotFound, AccountState, PositionState,
                         TargetWeight, StrategyStatus, Tick, AdminCmd, StrategyView>;

static_assert(std::is_trivially_copyable_v<Msg> && std::is_trivially_copyable_v<GatewayCmd>);

// 写盘的布局。和 research/data/recfile.py 里是同一组数字。
static_assert(sizeof(Bbo) == 56 && offsetof(Bbo, instrument_id) == 16 && offsetof(Bbo, bid) == 24);
static_assert(sizeof(Kline) == 88 && offsetof(Kline, instrument_id) == 24 &&
              offsetof(Kline, open) == 32 && offsetof(Kline, volume) == 64 &&
              offsetof(Kline, liquidity) == 72);
static_assert(sizeof(Funding) == 56 && offsetof(Funding, mark) == 24 &&
              offsetof(Funding, rate) == 40);
static_assert(sizeof(MdStatus) == 24 && offsetof(MdStatus, venue) == 8);
static_assert(sizeof(ExecReport) == 48 && offsetof(ExecReport, cl_id) == 8 &&
              offsetof(ExecReport, instrument_id) == 16 && offsetof(ExecReport, status) == 20 &&
              offsetof(ExecReport, reason) == 21 && offsetof(ExecReport, side) == 22 &&
              offsetof(ExecReport, is_maker) == 23 && offsetof(ExecReport, fill_price) == 24 &&
              offsetof(ExecReport, fee) == 40);
static_assert(sizeof(Exec) == 64 && offsetof(Exec, report) == 16);
static_assert(sizeof(NotFound) == 24);
static_assert(sizeof(AccountState) == 56 && offsetof(AccountState, wallet) == 32);
static_assert(sizeof(PositionState) == 48 && offsetof(PositionState, position) == 24);
static_assert(sizeof(TargetWeight) == 32 && offsetof(TargetWeight, weight) == 24);
static_assert(sizeof(StrategyStatus) == 16 && sizeof(Tick) == 8 && sizeof(AdminCmd) == 24);
static_assert(sizeof(StrategyView) == 24);

} // namespace quant::core

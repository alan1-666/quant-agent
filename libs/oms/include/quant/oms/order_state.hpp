#pragma once

// 订单状态机（架构文档 §5.1）。一张订单从发出到结束只会沿这里列出的边走，
// 表里没有的（状态，事件）组合一律拒绝，由调用方计数并告警。
//
//   PendingNew ─Ack→ New ─PartialFill→ PartiallyFilled ─Fill→ Filled
//        │            │                      │
//        │            └──CancelRequested─────┴→ PendingCancel ─CancelAck→ Canceled
//        └─Reject→ Rejected
//   没有结束的都可以 ─Timeout→ Unknown ─（查到回报）→ 回到对应的正常状态
//                                 └─NotFound→ Rejected
// New 和 PartiallyFilled 只有吃单才会超时：它不该留在场上。挂单等多久都正常，由调用方分清楚。

#include <cstdint>
#include <optional>

namespace quant::oms {

enum class State : std::uint8_t {
    PendingNew,      // 已发出，交易所还没确认
    New,             // 挂在场上
    PartiallyFilled, // 成交了一部分，剩下的还挂着
    PendingCancel,   // 撤单已发出，还没确认
    Unknown,         // 该来的回报超时没来，正在查单
    Filled,          // 以下三个是终态
    Canceled,
    Rejected,
};

enum class Event : std::uint8_t {
    Ack, // 交易所确认收到
    PartialFill,
    Fill, // 全部成交
    Reject,
    CancelRequested, // 我们发出了撤单
    CancelAck,       // 订单被撤（我们撤的，或者 IOC 剩余部分过期）
    Timeout,         // 等回报超时
    NotFound,        // 查单结果：交易所没有这张单
};

constexpr bool is_terminal(State s) {
    return s == State::Filled || s == State::Canceled || s == State::Rejected;
}

// 合法就返回下一个状态，不合法返回空。
constexpr std::optional<State> next(State s, Event e) {
    using enum State;
    switch (s) {
    case PendingNew:
        switch (e) {
        case Event::Ack:
            return New;
        case Event::PartialFill:
            return PartiallyFilled; // 成交回报可能比确认先到
        case Event::Fill:
            return Filled;
        case Event::Reject:
            return Rejected;
        case Event::CancelAck:
            return Canceled;
        case Event::Timeout:
            return Unknown;
        default:
            return {};
        }
    case New:
    case PartiallyFilled:
        switch (e) {
        case Event::PartialFill:
            return PartiallyFilled;
        case Event::Fill:
            return Filled;
        case Event::CancelRequested:
            return PendingCancel;
        case Event::CancelAck:
            return Canceled;
        case Event::Timeout:
            return Unknown;
        default:
            return {};
        }
    case PendingCancel:
        switch (e) {
        case Event::PartialFill:
            return PendingCancel; // 撤单在路上时还可能成交
        case Event::Fill:
            return Filled;
        case Event::CancelAck:
            return Canceled;
        case Event::Timeout:
            return Unknown;
        default:
            return {};
        }
    case Unknown:
        switch (e) {
        case Event::Ack:
            return New;
        case Event::PartialFill:
            return PartiallyFilled;
        case Event::Fill:
            return Filled;
        case Event::Reject:
            return Rejected;
        case Event::CancelAck:
            return Canceled;
        case Event::NotFound:
            return Rejected;
        default:
            return {};
        }
    case Filled:
    case Canceled:
    case Rejected:
        return {};
    }
    return {};
}

} // namespace quant::oms

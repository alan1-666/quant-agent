#include "quant/oms/order_state.hpp"

#include <map>
#include <utility>

#include <gtest/gtest.h>

using namespace quant::oms;

// 状态机的每一条边都列在这里；没列的（状态，事件）组合必须全部被拒绝。
TEST(OrderState, ExactlyTheseTransitionsAreAllowed) {
    using enum State;
    using E = Event;
    const std::map<std::pair<State, Event>, State> allowed = {
        {{PendingNew, E::Ack}, New},
        {{PendingNew, E::PartialFill}, PartiallyFilled},
        {{PendingNew, E::Fill}, Filled},
        {{PendingNew, E::Reject}, Rejected},
        {{PendingNew, E::CancelAck}, Canceled},
        {{PendingNew, E::Timeout}, Unknown},
        {{New, E::PartialFill}, PartiallyFilled},
        {{New, E::Fill}, Filled},
        {{New, E::CancelRequested}, PendingCancel},
        {{New, E::CancelAck}, Canceled},
        {{New, E::Timeout}, Unknown},
        {{PartiallyFilled, E::PartialFill}, PartiallyFilled},
        {{PartiallyFilled, E::Fill}, Filled},
        {{PartiallyFilled, E::CancelRequested}, PendingCancel},
        {{PartiallyFilled, E::CancelAck}, Canceled},
        {{PartiallyFilled, E::Timeout}, Unknown},
        {{PendingCancel, E::PartialFill}, PendingCancel},
        {{PendingCancel, E::Fill}, Filled},
        {{PendingCancel, E::CancelAck}, Canceled},
        {{PendingCancel, E::Timeout}, Unknown},
        {{Unknown, E::Ack}, New},
        {{Unknown, E::PartialFill}, PartiallyFilled},
        {{Unknown, E::Fill}, Filled},
        {{Unknown, E::Reject}, Rejected},
        {{Unknown, E::CancelAck}, Canceled},
        {{Unknown, E::NotFound}, Rejected},
    };
    int checked = 0;
    for (int s = 0; s <= static_cast<int>(Rejected); ++s)
        for (int e = 0; e <= static_cast<int>(E::NotFound); ++e) {
            auto key = std::pair(static_cast<State>(s), static_cast<Event>(e));
            auto it = allowed.find(key);
            auto got = next(key.first, key.second);
            if (it == allowed.end())
                EXPECT_FALSE(got) << "状态 " << s << " 不该接受事件 " << e;
            else
                EXPECT_EQ(got, it->second) << "状态 " << s << " 事件 " << e;
            ++checked;
        }
    EXPECT_EQ(checked, 8 * 8);
}

TEST(OrderState, TerminalStatesAcceptNothing) {
    for (State s : {State::Filled, State::Canceled, State::Rejected}) {
        EXPECT_TRUE(is_terminal(s));
        for (int e = 0; e <= static_cast<int>(Event::NotFound); ++e)
            EXPECT_FALSE(next(s, static_cast<Event>(e)));
    }
    for (State s : {State::PendingNew, State::New, State::PartiallyFilled, State::PendingCancel,
                    State::Unknown})
        EXPECT_FALSE(is_terminal(s));
}

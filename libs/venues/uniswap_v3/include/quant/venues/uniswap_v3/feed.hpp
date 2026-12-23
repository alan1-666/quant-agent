#pragma once

// 池子的行情解析：节点的响应 → Bbo 和 1 分钟线。纯函数式的类，不碰网络、不取时间。
//
// 两边分工：request 说下一步该问什么（JSON-RPC 批量请求的正文），on_frame 吃进响应。
// 每条响应带着编号，编号说明它是什么；从头重新对也是它自己决定的，不靠外面叫。
// 所以录下来的响应（连同收到的时间，包括让它报错的那些）按顺序喂给一个配置相同的新 Feed，
// 结果完全一样。
//
// K 线的口径和研究侧的 bars.py 逐位一致：开盘价是上一分钟的收盘价，没有成交的分钟也有一根，
// 价格只在最后取一次最近值，gas 价取这一分钟最后一个有事件的块。
//
// 怎么知道没漏事件：拿事件推出来的价格、流动性、tick，和同一个块上合约自己的状态比，要完全相等。
// 怎么发现回滚：每次都重新问一遍上次处理到的那个块，哈希变了就是回滚。

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "quant/core/msg.hpp"
#include "quant/core/refdata.hpp"

namespace quant::venues::uniswap_v3 {

// 节点没给出能用的回答：连不上、报错、格式不对，或者数据前后对不上。换一个节点再问。
struct NodeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct FeedConfig {
    core::Instrument instrument{};
    std::string pool{};
    std::int64_t bars_from_ns{};
    std::int64_t confirmations{}; // 0 到 50
    std::int64_t log_chunk{};
};

class Feed {
public:
    explicit Feed(FeedConfig config); // 配置不对抛 std::invalid_argument
    ~Feed();
    Feed(const Feed&) = delete;
    Feed& operator=(const Feed&) = delete;

    struct Request {
        std::string body;
        int calls{}; // 里面有几个调用，限频用
    };
    Request request() const;

    // 解析一份响应，得到的消息追加到 out。
    // 内容不对抛 NodeError：进度不变，换个节点重问就行。抛出之前可能已经往 out 里放了消息，
    // 那些都是有效的。连着 3 次都不对，可能是漏了事件、链回滚了，或者之前信错了哪个节点：
    // 丢掉进度，从还没给出去的那一分钟之前重新开始。给过的 K 线不会再给，但会核对内容。
    void on_frame(std::int64_t recv_ts, std::string_view body, std::vector<core::Msg>& out);

    // 还有活等着干（补历史、等区块头），应当马上发下一个请求，不用等下一次轮询。
    bool busy() const;
    std::int64_t head_time_s() const; // 见过的最新的块的时间，还没有就是 0
    std::uint64_t resets() const;     // 从头重新对过几次
    std::uint64_t conflicts() const;  // 重算出来和给过的不一样的 K 线，正常一直是 0

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quant::venues::uniswap_v3

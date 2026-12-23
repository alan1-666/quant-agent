#pragma once

// 限频：带权重的令牌桶。纯计算，不取时间、不起定时器，时间由调用方传（单调时钟的纳秒）。
//
// 容量怎么定：交易所多半按固定窗口计数（币安是每分钟一个窗口）。令牌桶在一个窗口里最多放出
// 「容量 + 一个窗口恢复的量」，这个和不能超过交易所的上限，不能只看其中一个。
// 例如上限每分钟 2400，可以用容量 1200、每分钟恢复 1200。
//
// 令牌桶只管得住自己发的。刚重启（桶是满的，本窗口却已经用掉一截），或者同一个 IP 上还有别的
// 程序在用，就要靠服务器告知的已用权重（on_used）：在那个窗口结束之前，总共只放行剩下的那些，
// 不会像桶那样慢慢恢复。启动后先单独发一个轻的请求，拿到已用权重再放开发；
// 第一个响应回来之前，它不知道窗口里已经用了多少。
//
// 用法（币安，每分钟一个窗口，按 UTC 整分钟重置；mono() 是现在的单调时钟，utc() 是现在的 UTC）：
//   if (!limiter.try_acquire(20, mono())) ...  // 等 wait_ns 那么久再来
//   // 发出时就记下所在的窗口何时结束。UTC 减掉一点余量（例如 0.2 秒）再算，
//   // 这样本机时钟比服务器快一点也不会提前放行。
//   const auto window_end = mono() + kMinute - (utc() - kMargin) % kMinute;
//   http.request(..., [=, &limiter](HttpResponse r) {
//       limiter.on_done(20);  // 先销账，再校正。没发出去、不确定的也要销
//       if (有 X-MBX-USED-WEIGHT-1M) limiter.on_used(used, 2400, window_end, mono());
//       limiter.on_response(r.status, r.header("Retry-After"), mono());
//   });
//
// 不排队：能不能发、还要等多久由它回答，等着的请求谁先谁后由网关定（撤单要排在下单前面）。

#include <cstdint>
#include <string_view>

namespace quant::net {

class RateLimiter {
public:
    // 每 period_ns 匀速恢复 refill 个权重，攒到 capacity 为止。开始时是满的。
    // 参数不为正，或者大到会溢出，抛 std::invalid_argument。
    RateLimiter(std::int64_t capacity, std::int64_t refill, std::int64_t period_ns,
                std::int64_t now_ns);

    // 要发 weight 这么重的请求还得等多少纳秒，0 = 现在就能发。不扣令牌。
    // weight 不为正，或者比容量还大（永远等不到），抛 std::invalid_argument。
    std::int64_t wait_ns(std::int64_t weight, std::int64_t now_ns);

    // 能发就扣掉令牌并返回 true，这个请求从此算「在途」，直到 on_done。
    bool try_acquire(std::int64_t weight, std::int64_t now_ns);

    // 一个 try_acquire 过的请求有了结果，不管是什么结果，恰好调一次。不退令牌。
    // 只有 on_used 用得到它；从不调 on_used 的话可以不管。
    // 比在途的总数还多，说明多调了，抛 std::invalid_argument。
    void on_done(std::int64_t weight);

    // 服务器告知窗口里已经用了 used（上限是 limit）。到 window_end_ns 为止，总共只再放行
    // 「limit − used − 还在途的」：在途的请求可能还没算进 used。同一个窗口里只往少了调，
    // 因为响应会乱序，晚到的可能是更早的、更小的数字。
    // window_end_ns 是发出这个请求时所在的窗口的结束时刻，和 now_ns 用同一个钟。不能等响应
    // 回来再算：跨过整分钟的话，会把上一个窗口的已用算到新窗口头上，白等一分钟。
    // 窗口已经结束的不管。结束时刻远得离谱（多半是用错了钟）抛 std::invalid_argument。
    void on_used(std::int64_t used, std::int64_t limit, std::int64_t window_end_ns,
                 std::int64_t now_ns);

    // 每个响应都可以交给它。429、418 按 Retry-After（整数秒）封住，其余状态码不动。
    // 缺这个头或者不是整数秒时，429 封 1 分钟，418（IP 已经被封）封 5 分钟。
    void on_response(int status, std::string_view retry_after, std::int64_t now_ns);

    // 接下来 duration_ns 之内一律不放行。已经封到更晚的不会提前解开。
    void block_for(std::int64_t duration_ns, std::int64_t now_ns);

private:
    void advance(std::int64_t now_ns);

    // 令牌乘以 period_ns 存成整数，恢复量就是 refill × 经过的纳秒，没有舍入。
    std::int64_t full_, refill_, period_ns_, level_, last_ns_;
    std::int64_t blocked_until_;
    std::int64_t in_flight_ = 0;                // 放行了、还没有结果的权重
    std::int64_t window_end_, window_left_ = 0; // 服务器的窗口何时结束，之前还能放行多少
};

} // namespace quant::net

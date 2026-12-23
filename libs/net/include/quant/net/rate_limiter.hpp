#pragma once

// 限频：带权重的令牌桶。纯计算，不取时间、不起定时器，时间由调用方传（单调时钟的纳秒）。
//
// 容量怎么定：交易所多半按固定窗口计数（币安是每分钟一个窗口）。令牌桶在一个窗口里最多放出
// 「容量 + 一个窗口恢复的量」，这个和不能超过交易所的上限，不能只看其中一个。
// 例如上限每分钟 2400，可以用容量 1200、每分钟恢复 1200。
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

    // 能发就扣掉令牌并返回 true。
    bool try_acquire(std::int64_t weight, std::int64_t now_ns);

    // 服务器告知本窗口已经用了 used（上限是 limit）。剩下的比桶里少就按服务器的来。
    // 只往少了校正：响应里的数字不含还在路上的请求，照它往多了调会超发。
    void on_used(std::int64_t used, std::int64_t limit, std::int64_t now_ns);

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
};

} // namespace quant::net

#include "quant/net/rate_limiter.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace quant::net {
namespace {

constexpr std::int64_t kSec = 1'000'000'000;
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
// 封禁和窗口最长算到这么久，防止溢出，也拦住用错的钟。币安最长封 3 天，最长的窗口是 1 天。
constexpr std::int64_t kMaxBlockSec = 30 * 86'400;

} // namespace

RateLimiter::RateLimiter(std::int64_t capacity, std::int64_t refill, std::int64_t period_ns,
                         std::int64_t now_ns)
    : full_(0), refill_(refill), period_ns_(period_ns), level_(0), last_ns_(now_ns),
      blocked_until_(now_ns), window_end_(now_ns) {
    if (capacity <= 0 || refill <= 0 || period_ns <= 0)
        throw std::invalid_argument("限频参数必须为正");
    if (capacity > kMax / 2 / period_ns || refill > kMax / 2)
        throw std::invalid_argument("限频参数太大");
    full_ = level_ = capacity * period_ns;
}

void RateLimiter::advance(std::int64_t now_ns) {
    if (now_ns <= last_ns_) // 时间没走，或者倒退了：不恢复
        return;
    const std::int64_t dt = now_ns - last_ns_;
    last_ns_ = now_ns;
    const std::int64_t missing = full_ - level_;
    // 先比再乘，隔了很久才来问也不会溢出
    level_ = dt > missing / refill_ ? full_ : level_ + dt * refill_;
}

std::int64_t RateLimiter::wait_ns(std::int64_t weight, std::int64_t now_ns) {
    if (weight <= 0 || weight > full_ / period_ns_)
        throw std::invalid_argument("请求的权重不为正，或者超过了限频的容量");
    advance(now_ns);
    const std::int64_t missing = weight * period_ns_ - level_;
    const std::int64_t refill_wait = missing > 0 ? (missing + refill_ - 1) / refill_ : 0;
    const std::int64_t window_wait = weight > window_left_ ? window_end_ - now_ns : 0;
    return std::max({refill_wait, window_wait, blocked_until_ - now_ns, std::int64_t{0}});
}

bool RateLimiter::try_acquire(std::int64_t weight, std::int64_t now_ns) {
    if (wait_ns(weight, now_ns) > 0)
        return false;
    level_ -= weight * period_ns_;
    in_flight_ += weight;
    if (now_ns < window_end_)
        window_left_ -= weight;
    return true;
}

void RateLimiter::on_done(std::int64_t weight) {
    if (weight <= 0 || weight > in_flight_)
        throw std::invalid_argument("销账的权重不为正，或者比在途的还多");
    in_flight_ -= weight;
}

void RateLimiter::on_used(std::int64_t used, std::int64_t limit, std::int64_t window_end_ns,
                          std::int64_t now_ns) {
    if (used < 0 || limit <= 0)
        throw std::invalid_argument("已用权重为负，或者上限不为正");
    if (window_end_ns <= now_ns)
        return;
    if (window_end_ns - now_ns > kMaxBlockSec * kSec)
        throw std::invalid_argument("窗口的结束时刻太远，多半和 now_ns 不是同一个钟");
    const std::int64_t left = std::max(limit - used - in_flight_, std::int64_t{0});
    // 结束时刻是每个请求各算各的，同一个窗口也会差一点；窗口至少几秒长，差不到 1 秒就是同一个。
    const bool same = now_ns < window_end_ && window_end_ns - window_end_ < kSec;
    window_left_ = same ? std::min(window_left_, left) : left;
    window_end_ = same ? std::max(window_end_, window_end_ns) : window_end_ns;
}

void RateLimiter::on_response(int status, std::string_view retry_after, std::int64_t now_ns) {
    if (status != 429 && status != 418)
        return;
    std::int64_t sec = 0;
    const char* end = retry_after.data() + retry_after.size();
    const auto [ptr, ec] = std::from_chars(retry_after.data(), end, sec);
    if (ec == std::errc::result_out_of_range)
        sec = kMaxBlockSec;
    else if (ec != std::errc{} || ptr != end || sec < 0)
        sec = status == 418 ? 300 : 60;
    block_for(std::min(sec, kMaxBlockSec) * kSec, now_ns);
}

void RateLimiter::block_for(std::int64_t duration_ns, std::int64_t now_ns) {
    if (duration_ns < 0)
        throw std::invalid_argument("封禁时长为负");
    blocked_until_ =
        std::max(blocked_until_, now_ns > kMax - duration_ns ? kMax : now_ns + duration_ns);
}

} // namespace quant::net

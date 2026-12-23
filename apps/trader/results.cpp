#include "results.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace quant::trader {

using nlohmann::json;

Results::Results(std::string dir, std::int64_t boot_ns,
                 std::map<std::uint32_t, approval::Mode> modes)
    : dir_(std::move(dir)), boot_(boot_ns), modes_(std::move(modes)) {}

Results::~Results() {
    if (!flush())
        log("admin", "退出时还有 " + std::to_string(lines_.size()) + " 行结果没写进去");
    if (fd_ >= 0)
        ::close(fd_);
}

const char* Results::mode(std::uint32_t account) const {
    return modes_.at(account) == approval::Mode::Live ? "live" : "paper";
}

void Results::fill(const FillView& f) {
    const core::ExecReport& r = f.exec.report;
    lines_.push_back(json{
        {"t", "fill"},
        {"account_id", f.exec.account_id},
        {"seq", ++fill_seq_[f.exec.account_id]},
        {"boot", boot_},
        {"mode", mode(f.exec.account_id)},
        {"strategy_id", f.strategy_id},
        {"instrument_id", r.instrument_id},
        {"ts_ns", r.ts_ns},
        {"cl_id", r.cl_id},
        {"side", r.side == core::Side::Buy ? 1 : -1},
        {"is_maker", r.is_maker},
        {"price", r.fill_price},
        {"qty", r.fill_qty},
        {"fee", r.fee}}.dump());
}

void Results::equity(const EquityView& e, Money fees, Money funding) {
    lines_.push_back(json{
        {"t", "equity"},
        {"account_id", e.account_id},
        {"ts_ns", e.ts},
        {"mode", mode(e.account_id)},
        {"strategy_id", e.strategy_id},
        {"equity", e.equity},
        {"fees", fees},
        {"funding",
         funding}}.dump());
}

void Results::event(const Event& e) {
    // 说明文字里可能带着策略模块给的内容，不是合法 UTF-8 时换成替代符，不能让整行写不出来
    lines_.push_back(json{
        {"t", "event"},
        {"boot", boot_},
        {"seq", ++event_seq_},
        {"ts_ns", e.ts},
        {"kind", e.kind},
        {"scope", e.scope},
        {"detail",
         e.detail}}.dump(-1, ' ', false, json::error_handler_t::replace));
}

bool Results::open_next() {
    std::array<char, 16> no{};
    std::snprintf(no.data(), no.size(), "-%06d", ++file_no_);
    const std::string path = dir_ + "/" + std::to_string(boot_) + no.data() + ".jsonl";
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0600);
    written_ = 0;
    return fd_ >= 0;
}

bool Results::flush() {
    constexpr std::uint64_t kFileMax = 64ull << 20;
    while (!lines_.empty()) {
        const std::string line = lines_.front() + "\n";
        ssize_t n = fd_ >= 0 || open_next() ? ::write(fd_, line.data(), line.size()) : -1;
        if (n != static_cast<ssize_t>(line.size())) {
            const int error = errno;
            if (!std::exchange(failing_, true))
                log("admin", "结果文件写不进去，先攒着：" + std::system_category().message(error));
            // 可能写了半行。ship.py 把没有换行的结尾当成「还没写完」，所以整行写到下一个文件里
            if (fd_ >= 0)
                ::close(std::exchange(fd_, -1));
            return false;
        }
        failing_ = false;
        lines_.pop_front();
        written_ += line.size();
        if (written_ >= kFileMax)
            ::close(std::exchange(fd_, -1));
    }
    return true;
}

} // namespace quant::trader

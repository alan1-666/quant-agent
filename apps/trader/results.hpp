#pragma once

// 结果文件：成交、每分钟权益、事件，一行一个 JSON，由 research/live/ship.py 灌进数据库。
// 格式和字段见 docs/notes/approval.md，一个不能多、一个不能少。只在 admin 线程用。

#include <cstdint>
#include <deque>
#include <map>
#include <string>

#include "common.hpp"
#include "quant/approval/approval.hpp"

namespace quant::trader {

class Results {
public:
    Results(std::string dir, std::int64_t boot_ns, std::map<std::uint32_t, approval::Mode> modes);
    ~Results();
    Results(const Results&) = delete;
    Results& operator=(const Results&) = delete;

    void fill(const FillView& f);
    void equity(const EquityView& e, Money fees, Money funding);
    void event(const Event& e);
    // 把攒着的写出去。写不进去不抛：留着，下次再试，返回 false。
    bool flush();
    std::size_t pending() const { return lines_.size(); }

private:
    const char* mode(std::uint32_t account) const;
    bool open_next();

    std::string dir_;
    std::int64_t boot_;
    std::map<std::uint32_t, approval::Mode> modes_;
    std::map<std::uint32_t, std::int64_t> fill_seq_; // 每个账户各数各的
    std::int64_t event_seq_ = 0;
    std::deque<std::string> lines_;
    int fd_ = -1;
    int file_no_ = 0;
    std::uint64_t written_ = 0;
    bool failing_ = false;
};

} // namespace quant::trader

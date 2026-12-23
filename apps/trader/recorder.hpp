#pragma once

// 录制行情：每个场所每小时两个文件，归一化行情和原始帧。跑在自己的线程上。
//
//   <record_dir>/<场所>/market-20261223T07-<构建哈希前 8 位>.rec
//   <record_dir>/<场所>/raw-20261223T07-<构建哈希前 8 位>.rec
//
// 小时按收到时间算（UTC）。同一小时里换了构建会另开一个文件：一个文件里不混两个构建的内容。
// 录制是附带的：磁盘快满了、写不进去，都只停录制并告警，不影响交易。

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common.hpp"
#include "quant/core/recfile.hpp"

namespace quant::trader {

class Recorder {
public:
    Recorder(std::string dir, std::string build, std::int64_t min_free_bytes, Events& events);

    void market(core::Venue venue, const core::Msg& msg);
    void raw(core::Venue venue, std::int64_t recv_ts, std::uint32_t conn,
             std::span<const char> frame);
    // 每轮循环调一次：每秒把缓冲写出去，每 10 秒看一次磁盘。now 是 UTC。
    void step(std::int64_t now);
    void close(); // 写完并落盘

    // 别的线程可以读
    bool stopped() const { return stopped_.load(); }
    std::uint64_t skipped() const { return skipped_.load(); } // 停止期间没录的条数

private:
    struct File {
        std::int64_t hour = -1;
        std::unique_ptr<core::RecWriter> writer;
    };
    struct Venue {
        core::Venue venue{};
        File market, raw;
    };
    core::RecWriter& writer(core::Venue venue, core::RecKind kind, std::int64_t recv_ts);
    void stop(std::int64_t now, const std::string& why);
    void check_disk(std::int64_t now);

    std::string dir_, build_;
    std::int64_t min_free_;
    Events& events_;
    std::vector<Venue> venues_;
    std::int64_t now_ = 0, next_flush_ = 0, next_check_ = 0;
    std::atomic<bool> stopped_{false};
    std::atomic<std::uint64_t> skipped_{0};
};

} // namespace quant::trader

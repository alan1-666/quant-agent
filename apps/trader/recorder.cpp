#include "recorder.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <filesystem>
#include <system_error>
#include <utility>

namespace quant::trader {

using namespace core;

namespace {
std::int64_t received(const Msg& msg) {
    return std::visit(
        [](const auto& m) -> std::int64_t {
            if constexpr (requires { m.recv_ts; })
                return m.recv_ts;
            else
                return 0; // 只会收到行情，都有收到时间
        },
        msg);
}
} // namespace

Recorder::Recorder(std::string dir, std::string build, std::int64_t min_free_bytes, Events& events)
    : dir_(std::move(dir)), build_(std::move(build)), min_free_(min_free_bytes), events_(events) {}

RecWriter& Recorder::writer(core::Venue venue, RecKind kind, std::int64_t recv_ts) {
    auto it = std::ranges::find(venues_, venue, &Venue::venue);
    if (it == venues_.end())
        it = venues_.insert(venues_.end(), Venue{.venue = venue, .market = {}, .raw = {}});
    File& f = kind == RecKind::Raw ? it->raw : it->market;
    // 收到时间偶尔会往回退一点（系统校时），那也不回头去写上一个小时的文件
    const std::int64_t hour = std::max(recv_ts / kHourNs, f.hour);
    if (!f.writer || hour != f.hour) {
        if (f.writer)
            f.writer->sync();
        f.writer.reset();
        const std::string folder = dir_ + "/" + std::string(to_string(venue));
        std::filesystem::create_directories(folder);
        const auto sec = static_cast<std::time_t>(hour * 3600);
        std::tm tm{};
        ::gmtime_r(&sec, &tm);
        std::array<char, 32> when{};
        std::strftime(when.data(), when.size(), "%Y%m%dT%H", &tm);
        f.writer =
            std::make_unique<RecWriter>(folder + (kind == RecKind::Raw ? "/raw-" : "/market-") +
                                            when.data() + "-" + build_.substr(0, 8) + ".rec",
                                        kind, build_);
        f.hour = hour;
    }
    return *f.writer;
}

void Recorder::market(core::Venue venue, const Msg& msg) {
    if (stopped_) {
        ++skipped_;
        return;
    }
    try {
        writer(venue, RecKind::Market, received(msg)).write(msg);
    } catch (const std::exception& e) {
        stop(now_, e.what());
    }
}

void Recorder::raw(core::Venue venue, std::int64_t recv_ts, std::uint32_t conn,
                   std::span<const char> frame) {
    if (stopped_) {
        ++skipped_;
        return;
    }
    try {
        writer(venue, RecKind::Raw, recv_ts).write_raw(recv_ts, conn, frame);
    } catch (const std::exception& e) {
        stop(now_, e.what());
    }
}

void Recorder::stop(std::int64_t now, const std::string& why) {
    if (stopped_.exchange(true))
        return;
    venues_.clear();
    next_check_ = now + 10 * kSecondNs;
    events_.add("recorder",
                {.ts = now, .kind = "recorder_stopped", .scope = "all", .detail = {{"why", why}}});
}

void Recorder::check_disk(std::int64_t now) {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    const auto space = std::filesystem::space(dir_, ec);
    const auto free = ec ? std::int64_t{0} : static_cast<std::int64_t>(space.available);
    const std::string left = "磁盘只剩 " + std::to_string(free >> 20) + " MB";
    if (!stopped_ && free < min_free_) {
        stop(now, left);
    } else if (stopped_ && free >= min_free_ + min_free_ / 10) { // 多出一成才恢复，免得来回跳
        stopped_ = false;
        events_.add("recorder", {.ts = now, .kind = "recorder_resumed", .scope = "all"});
    }
}

void Recorder::step(std::int64_t now) {
    now_ = now;
    if (now >= next_check_) {
        next_check_ = now + 10 * kSecondNs;
        check_disk(now);
    }
    if (now >= next_flush_ && !stopped_) {
        next_flush_ = now + kSecondNs;
        try {
            for (auto& v : venues_)
                for (File* f : {&v.market, &v.raw})
                    if (f->writer)
                        f->writer->flush();
        } catch (const std::exception& e) {
            stop(now, e.what());
        }
    }
}

void Recorder::close() {
    try {
        for (auto& v : venues_)
            for (File* f : {&v.market, &v.raw})
                if (f->writer)
                    f->writer->sync();
    } catch (const std::exception& e) {
        stop(now_, e.what());
    }
    venues_.clear();
}

} // namespace quant::trader

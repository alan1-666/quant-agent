#pragma once

// 练习项 X3 的联网部分：订阅币安 U 本位永续的增量深度，按官方流程把本地盘口对上，边对边录。
// 只读公开行情，不带任何凭证，也不和 trader 相连。
//
// 官方流程：先存增量 → 取 REST 快照 → 丢掉比快照旧的 → 第一条要跨过快照编号 → 之后 pu 接上一条的
// u，断了就重取快照。规则本身在 md::BookSync，这里管的是「什么时候能去取」：
//   一份快照 20 权重，每个 IP 每分钟一共 2400，几百个品种要排队，一次只发一个请求。
//   排在后面的品种只留最新的一条增量，快轮到了才开始攒，不然排队的十几分钟里内存会被占满。
//   断线重连不清盘口：接得上就继续用，接不上才重取，免得一断线几百个品种又排一遍队。
//
// 线程：全部在跑 io_context 的那一个线程上。写文件失败、磁盘不够、IP 被封（418），
// 都从 io_context::run 抛出来，让程序退出：录制停了要让人看见。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include "depth_books.hpp"
#include "quant/core/recfile.hpp"
#include "quant/net/endpoint.hpp"
#include "quant/net/ws_client.hpp"

namespace quant::mdbench {

struct DepthRecorderConfig {
    // 2026-12-24 对着官方文档核实：增量深度在 /public 下，一条连接最多 1024 个流。
    net::Endpoint rest{.host = "fapi.binance.com"};
    net::WsConfig stream{.endpoint = {.host = "fstream.binance.com"},
                         .rotate_after = std::chrono::hours(23)}; // 满 24 小时会被断开
    std::vector<std::string> symbols{};                           // 空 = 全部
    std::filesystem::path out;                                    // 目录，要已经存在
    // 每分钟最多用这么多请求权重。上限 2400 是整个 IP 共用的，默认只用一半，给别的程序留着。
    std::int64_t weight_per_minute = 1200;
    std::int64_t min_free_bytes = std::int64_t{10} << 30;
    // 取快照之前先攒这么久的增量。快照可能比推送旧一点，攒的要盖得住这个差。
    std::chrono::milliseconds warm{1'000};
    // 每隔这么久拿一个品种的 REST 快照核对前 10 档，0 = 不核对。一次 2 权重。
    std::chrono::milliseconds check_every{0};
    std::size_t streams_per_connection = 200; // 名单写在网址里，太长会被拒，所以不用满 1024
};

struct DepthStats {
    std::size_t symbols{}, usable{}, waiting{}; // waiting：排队等快照的
    int connections{}, open{};
    std::uint64_t frames{}, bad_frames{}, gaps{}, duplicates{}, disconnects{};
    std::uint64_t snapshots{}, snapshots_failed{}, limited{}; // limited：被 429 挡回来
    // 核对：一致、不一致、没法比（快照比手里最早的样子还旧）。levels 是一共比过多少档
    std::uint64_t checks_ok{}, checks_bad{}, checks_skipped{}, checked_levels{};
    std::string last_problem{}; // 最近一次出的问题
};

// 录制文件：每小时一个，开头先写一份品种表。小时按收到时间算（UTC）。写不进去就抛异常。
class DepthFile {
public:
    DepthFile(std::filesystem::path dir, std::string symbols_frame)
        : dir_(std::move(dir)), table_(std::move(symbols_frame)) {}
    void write(std::int64_t ts, std::uint32_t conn, std::string_view text);
    void flush();
    void sync();

private:
    std::filesystem::path dir_;
    std::string table_;
    std::unique_ptr<core::RecWriter> writer_;
    std::int64_t hour_ = -1;
};

class DepthRecorder {
public:
    using Books = DepthBooks<md::VectorBook>;

    // 构造完就开始：先拉品种信息，再连推送。
    DepthRecorder(boost::asio::io_context& io, boost::asio::ssl::context& tls,
                  DepthRecorderConfig config);
    ~DepthRecorder();
    DepthRecorder(const DepthRecorder&) = delete;
    DepthRecorder& operator=(const DepthRecorder&) = delete;

    void stop(); // 断开，文件落盘

    DepthStats stats() const;
    // 品种信息到了之后才有。
    const std::vector<core::Instrument>& instruments() const;
    const Books* books() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quant::mdbench

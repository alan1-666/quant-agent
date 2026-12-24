#include "depth_recorder.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/steady_timer.hpp>

#include "quant/core/clock.hpp"
#include "quant/core/recfile.hpp"
#include "quant/net/http_client.hpp"
#include "quant/net/rate_limiter.hpp"

namespace quant::mdbench {

using core::mono_now_ns;
using core::utc_now_ns;

namespace {

constexpr std::int64_t kSec = 1'000'000'000, kMinute = 60 * kSec, kHour = 60 * kMinute;
constexpr std::int64_t kWeightLimit = 2400;          // 每个 IP 每分钟
constexpr std::int64_t kSnapshotWeight = 20;         // limit=1000
constexpr std::int64_t kBurst = 2 * kSnapshotWeight; // 最多连着发两份快照
constexpr std::int64_t kCheckWeight = 2;             // limit=10
constexpr std::size_t kWarmAhead = 8;                // 队头这么多个品种开始攒增量
// 核对：快照取前 10 档；本地多留一些，因为动过的档要排除掉；最多记这么多个样子
constexpr std::size_t kCheckLevels = 10, kKeepLevels = 100, kCheckHistory = 200;

// 流名要小写，非字母数字的要转义：有几个品种的代码是中文。
std::string stream_name(const std::string& symbol) {
    std::string out;
    for (const char c : symbol) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0) {
            out += static_cast<char>(std::tolower(u));
        } else {
            constexpr char kDigits[] = "0123456789ABCDEF";
            out += {'%', kDigits[u >> 4], kDigits[u & 15]};
        }
    }
    return out + "@depth@100ms";
}
std::string escaped(const std::string& symbol) {
    std::string out;
    for (const char c : symbol) {
        const auto u = static_cast<unsigned char>(c);
        constexpr char kDigits[] = "0123456789ABCDEF";
        if (std::isalnum(u) != 0)
            out += c;
        else
            out += {'%', kDigits[u >> 4], kDigits[u & 15]};
    }
    return out;
}

} // namespace

void DepthFile::write(std::int64_t ts, std::uint32_t conn, std::string_view text) {
    // 系统校时可能往回拨一点，那也不回头写上一个小时的文件
    if (const std::int64_t h = std::max(ts / kHour, hour_); h != hour_) {
        sync();
        const auto sec = static_cast<std::time_t>(ts / kSec);
        std::tm tm{};
        ::gmtime_r(&sec, &tm);
        std::array<char, 40> name{};
        std::strftime(name.data(), name.size(), "depth-%Y%m%dT%H%M%S.rec", &tm);
        writer_ = std::make_unique<core::RecWriter>(dir_ / name.data(), core::RecKind::Raw,
                                                    "depth_record-1");
        hour_ = h;
        writer_->write_raw(ts, 0, table_);
    }
    writer_->write_raw(ts, conn, text);
}
void DepthFile::flush() {
    if (writer_)
        writer_->flush();
}
void DepthFile::sync() {
    if (writer_)
        writer_->sync();
}

struct DepthRecorder::Impl {
    using Applied = Books::Applied;

    struct Symbol {
        bool queued = false;    // 在队里，或者请求正在路上
        std::int64_t warm_ = 0; // 从什么时候开始攒增量，0 = 还没开始
    };
    struct Shard {
        std::uint32_t index{};
        std::size_t from{}, to{}; // 管哪一段品种
        std::unique_ptr<net::WsClient> ws{};
        std::set<std::uint32_t> open{};
    };
    struct View { // 处理完一条增量之后，盘口的前若干档
        std::int64_t first_id{}, last_id{};
        std::array<std::vector<md::Level>, 2> top;     // 下标是 Side
        std::array<std::vector<md::Level>, 2> changed; // 这条增量动过的档
    };
    struct Check { // 正在核对的那个品种
        std::size_t symbol{};
        std::deque<View> views{}; // 从发请求那一刻起，盘口的每一个样子
        std::optional<DepthFrame> snapshot{};
    };

    boost::asio::io_context& io;
    boost::asio::ssl::context& tls;
    DepthRecorderConfig config;
    net::HttpClient http;
    net::RateLimiter limiter;
    boost::asio::steady_timer pump_timer, second_timer;
    std::vector<core::Instrument> instruments;
    std::optional<DepthParser> parser;
    std::optional<Books> books;
    std::vector<Symbol> symbols;
    std::vector<std::unique_ptr<Shard>> shards;
    std::deque<std::size_t> waiting;
    bool requesting = false;
    std::optional<Check> check;
    std::size_t next_check = 0;
    std::int64_t check_at = 0;
    std::optional<DepthFile> file;
    DepthFrame frame;
    DepthStats stats;
    bool stopped = false;

    Impl(boost::asio::io_context& i, boost::asio::ssl::context& t, DepthRecorderConfig c)
        : io(i), tls(t), config(std::move(c)), http(io, tls, config.rest),
          // 桶一开始是满的，任意一分钟里最多放出「容量 + 恢复量」，两样加起来正好是说好的上限
          limiter(kBurst, checked(config).weight_per_minute - kBurst, kMinute, mono_now_ns()),
          pump_timer(io), second_timer(io) {
        load();
        tick();
    }

    static const DepthRecorderConfig& checked(const DepthRecorderConfig& c) {
        if (c.weight_per_minute < 60 || c.weight_per_minute > kWeightLimit)
            throw std::invalid_argument("每分钟权重要在 60 到 2400 之间");
        if (c.streams_per_connection == 0 || c.streams_per_connection > 1024)
            throw std::invalid_argument("一条连接的流数要在 1 到 1024 之间");
        if (!std::filesystem::is_directory(c.out))
            throw std::invalid_argument("录制目录不存在：" + c.out.string());
        return c;
    }

    void problem(std::string what) { stats.last_problem = std::move(what); }

    // ---- REST ----

    // 扣掉权重再发。调用之前先看过 wait_ns。回调只在拿到 200 时给正文，别的情况给空。
    void get(std::string target, std::int64_t weight,
             std::function<void(std::optional<std::string>)> done) {
        if (!limiter.try_acquire(weight, mono_now_ns()))
            throw std::logic_error("没等到权重就发请求");
        requesting = true;
        // 币安的计数窗口按整分钟重置。多算 1 秒，本机时钟差一点也不会提前放行
        const std::int64_t window_end = mono_now_ns() + kMinute - (utc_now_ns() - kSec) % kMinute;
        http.request({.target = std::move(target)}, [this, weight, window_end,
                                                     done = std::move(done)](net::HttpResponse r) {
            if (r.stopped || stopped)
                return;
            requesting = false;
            const std::int64_t now = mono_now_ns();
            limiter.on_done(weight);
            if (const auto used =
                    core::parse_fixed(r.header("X-MBX-USED-WEIGHT-1M"), 0).value_or(-1);
                used >= 0)
                limiter.on_used(used, kWeightLimit, window_end, now);
            limiter.on_response(r.status, r.header("Retry-After"), now);
            if (r.outcome == net::Outcome::Ok && r.status == 200)
                return done(std::move(r.body));
            // 418 是 IP 已经被封。再连下去只会封得更久，直接退出让人来看
            if (r.status == 418)
                throw std::runtime_error("IP 被币安封了（418），停止录制");
            stats.limited += r.status == 429;
            problem(r.outcome == net::Outcome::Ok ? "REST 回了 " + std::to_string(r.status)
                                                  : "REST 请求失败：" + r.error);
            if (r.status != 429)
                limiter.block_for(kSec, now); // 429 已经按 Retry-After 封住了；其余的歇一秒再来
            done(std::nullopt);
        });
    }

    void load() {
        get("/fapi/v1/exchangeInfo", 1, [this](std::optional<std::string> body) {
            if (!body) {
                pump_timer.expires_after(
                    std::chrono::nanoseconds(limiter.wait_ns(1, mono_now_ns())));
                pump_timer.async_wait([this](boost::system::error_code ec) {
                    if (!ec)
                        load();
                });
                return;
            }
            instruments = parse_exchange_info(*body);
            if (!config.symbols.empty()) {
                std::vector<core::Instrument> wanted;
                for (const auto& name : config.symbols) {
                    const auto it = std::ranges::find(instruments, name, &core::Instrument::symbol);
                    if (it == instruments.end())
                        throw std::invalid_argument("不是正在交易的 U 本位永续：" + name);
                    wanted.push_back(*it);
                }
                instruments = std::move(wanted);
            }
            if (instruments.empty())
                throw std::runtime_error("一个永续都没有");
            parser.emplace(instruments);
            books.emplace(instruments, [](const auto&) { return md::VectorBook{}; });
            symbols.resize(instruments.size());
            file.emplace(config.out, symbols_frame(instruments));
            connect();
        });
    }

    // ---- 推送 ----

    void connect() {
        const std::size_t step = config.streams_per_connection;
        for (std::size_t from = 0; from < instruments.size(); from += step) {
            Shard* s = shards
                           .emplace_back(std::make_unique<Shard>(
                               Shard{.index = static_cast<std::uint32_t>(shards.size() + 1),
                                     .from = from,
                                     .to = std::min(from + step, instruments.size())}))
                           .get();
            net::WsConfig ws = config.stream;
            ws.target = "/public/stream?streams=";
            for (std::size_t i = s->from; i < s->to; ++i)
                ws.target += (i == s->from ? "" : "/") + stream_name(instruments[i].symbol);
            s->ws = std::make_unique<net::WsClient>(
                io, tls, std::move(ws),
                net::WsHandlers{
                    .on_open =
                        [this, s](std::uint32_t conn) {
                            s->open.insert(conn);
                            for (std::size_t i = s->from; i < s->to; ++i)
                                if (books->state(i) == Books::Sync::State::NeedSnapshot)
                                    want_snapshot(i);
                        },
                    .on_frame = [this, s](std::uint32_t conn, std::int64_t ts,
                                          std::string_view f) { on_frame(*s, conn, ts, f); },
                    .on_close =
                        [this, s](std::uint32_t conn, const std::string& why) {
                            s->open.erase(conn);
                            if (stopped || !s->open.empty())
                                return;
                            ++stats.disconnects;
                            problem("推送断开：" + why);
                            for (std::size_t i = s->from; i < s->to; ++i)
                                books->set_offline(i);
                        }});
        }
    }

    void on_frame(const Shard& s, std::uint32_t conn, std::int64_t ts, std::string_view text) {
        ++stats.frames;
        file->write(ts, s.index << 24 | (conn & 0xffffff), text);
        try {
            parser->parse(text, frame);
        } catch (const DepthError& e) {
            // 丢掉这一条。它是哪个品种的，那个品种的下一条就接不上，会自己重新同步
            ++stats.bad_frames;
            return problem(e.what());
        }
        if (frame.kind != DepthFrame::Kind::Update)
            return;
        const std::size_t i = frame.symbol;
        if (symbols[i].queued && symbols[i].warm_ == 0)
            books->forget(i); // 还没轮到，只留这一条
        const Applied applied = books->on_update(frame);
        if (applied == Applied::NeedSnapshot) {
            if (check && check->symbol == i)
                check.reset(); // 盘口刚清掉，没得比了
            want_snapshot(i);
        } else if (applied == Applied::Updated && check && check->symbol == i) {
            remember({.first_id = frame.first_id,
                      .last_id = frame.last_id,
                      .changed = {frame.bids, frame.asks}});
            compare();
        }
    }

    // ---- 快照排队 ----

    void want_snapshot(std::size_t i) {
        if (symbols[i].queued)
            return;
        symbols[i] = {.queued = true, .warm_ = 0};
        waiting.push_back(i);
        pump();
    }

    void pump() {
        if (stopped || requesting || waiting.empty())
            return;
        // 推送断着的先不取，取回来也接不上。连上时 on_open 会重新排进来
        std::erase_if(waiting, [this](std::size_t i) {
            const bool down = shards[i / config.streams_per_connection]->open.empty();
            if (down)
                symbols[i] = {};
            return down;
        });
        if (waiting.empty())
            return;
        const std::int64_t now = mono_now_ns();
        for (std::size_t n = 0; n < std::min(kWarmAhead, waiting.size()); ++n)
            if (std::int64_t& since = symbols[waiting[n]].warm_; since == 0)
                since = now;
        const std::size_t i = waiting.front();
        const std::int64_t ready =
            symbols[i].warm_ + std::chrono::nanoseconds(config.warm).count() - now;
        const std::int64_t wait = std::max(ready, limiter.wait_ns(kSnapshotWeight, now));
        if (wait > 0) {
            pump_timer.expires_after(std::chrono::nanoseconds(wait));
            pump_timer.async_wait([this](boost::system::error_code ec) {
                if (!ec)
                    pump();
            });
            return;
        }
        waiting.pop_front();
        get("/fapi/v1/depth?symbol=" + escaped(instruments[i].symbol) + "&limit=1000",
            kSnapshotWeight, [this, i](std::optional<std::string> body) {
                on_snapshot(i, std::move(body));
                pump();
            });
    }

    void on_snapshot(std::size_t i, std::optional<std::string> body) {
        symbols[i] = {};
        if (!body)
            return want_snapshot(i); // 重新排队。等多久由限频的桶管
        const std::string text = snapshot_frame(instruments[i].symbol, *body);
        file->write(utc_now_ns(), 0, text);
        try {
            parser->parse(text, frame);
        } catch (const DepthError& e) {
            ++stats.snapshots_failed;
            problem(e.what());
            return want_snapshot(i);
        }
        ++stats.snapshots;
        if (books->on_snapshot(frame) == Applied::NeedSnapshot) {
            ++stats.snapshots_failed; // 接不上：快照比攒下的增量还旧，或者中间丢了
            want_snapshot(i);
        }
    }

    // ---- 和 REST 核对 ----

    void remember(View v) {
        const auto& book = books->book(check->symbol);
        for (const auto side : {core::Side::Buy, core::Side::Sell})
            book.top(side, kKeepLevels, v.top[static_cast<std::size_t>(side)]);
        check->views.push_back(std::move(v));
        if (check->views.size() > kCheckHistory)
            check->views.pop_front();
    }

    void start_check() {
        if (check || requesting || !books || limiter.wait_ns(kCheckWeight, mono_now_ns()) > 0)
            return;
        for (std::size_t n = 0; n < symbols.size(); ++n) {
            const std::size_t i = next_check++ % symbols.size();
            if (!books->usable(i))
                continue;
            check = Check{.symbol = i};
            remember({.last_id = books->last_id(i)});
            get("/fapi/v1/depth?symbol=" + escaped(instruments[i].symbol) +
                    "&limit=" + std::to_string(kCheckLevels),
                kCheckWeight, [this, i](std::optional<std::string> body) {
                    if (!check) // 等应答的时候盘口断序了，已经不比了
                        return pump();
                    try {
                        if (!body)
                            throw DepthError("核对用的快照没拿到");
                        DepthFrame s;
                        parser->parse(snapshot_frame(instruments[i].symbol, *body), s);
                        check->snapshot = std::move(s);
                        compare();
                    } catch (const DepthError& e) {
                        problem(e.what());
                        check.reset();
                    }
                    pump();
                });
            return;
        }
    }

    // 快照对应编号 L 那一刻。先找本地处理到 L 为止的那个样子。推送是 100 毫秒合并一次的，
    // L 往往落在下一条增量的中间：那一条动过的价位走到哪一步不知道，排除掉，其余的必须完全一样。
    void compare() {
        if (!check->snapshot)
            return;
        const std::int64_t at = check->snapshot->last_id;
        const auto& views = check->views;
        if (views.back().last_id < at)
            return; // 推送还没走到那里，等下一条
        const auto next =
            std::ranges::find_if(views, [&](const View& v) { return v.last_id > at; });
        if (next == views.begin()) {
            ++stats.checks_skipped;
            return check.reset();
        }
        const View& mine = *std::prev(next);
        bool same = true;
        for (const auto side : {core::Side::Buy, core::Side::Sell}) {
            const auto k = static_cast<std::size_t>(side);
            const auto& theirs =
                side == core::Side::Buy ? check->snapshot->bids : check->snapshot->asks;
            const std::int64_t worst = theirs.empty() ? 0 : md::book_key(side, theirs.back().price);
            const auto untouched = [&](const std::vector<md::Level>& all) {
                std::vector<md::Level> out;
                for (const auto& l : all)
                    if (md::book_key(side, l.price) <= worst &&
                        (next == views.end() || next->first_id > at ||
                         std::ranges::find(next->changed[k], l.price, &md::Level::price) ==
                             next->changed[k].end()))
                        out.push_back(l);
                return out;
            };
            const auto a = untouched(mine.top[k]), b = untouched(theirs);
            same = same && a == b;
            stats.checked_levels += b.size();
        }
        ++(same ? stats.checks_ok : stats.checks_bad);
        if (!same)
            problem(instruments[check->symbol].symbol + " 的盘口和 REST 快照不一样，编号 " +
                    std::to_string(at));
        check.reset();
    }

    void tick() {
        if (std::filesystem::space(config.out).available <
            static_cast<std::uintmax_t>(config.min_free_bytes))
            throw std::runtime_error("磁盘空间不够了，停止录制");
        if (file)
            file->flush();
        const std::int64_t now = mono_now_ns();
        if (config.check_every.count() > 0 && now >= check_at) {
            check_at = now + std::chrono::nanoseconds(config.check_every).count();
            start_check();
        }
        second_timer.expires_after(
            std::min(std::chrono::milliseconds(1'000), config.check_every.count() > 0
                                                           ? config.check_every
                                                           : std::chrono::milliseconds(1'000)));
        second_timer.async_wait([this](boost::system::error_code ec) {
            if (!ec)
                tick();
        });
    }

    void stop() {
        if (std::exchange(stopped, true))
            return;
        pump_timer.cancel();
        second_timer.cancel();
        http.stop();
        for (auto& s : shards)
            s->ws->stop();
        if (file)
            file->sync();
    }
};

DepthRecorder::DepthRecorder(boost::asio::io_context& io, boost::asio::ssl::context& tls,
                             DepthRecorderConfig config)
    : impl_(std::make_unique<Impl>(io, tls, std::move(config))) {}
DepthRecorder::~DepthRecorder() = default;

void DepthRecorder::stop() {
    impl_->stop();
}

DepthStats DepthRecorder::stats() const {
    const Impl& m = *impl_;
    DepthStats s = m.stats;
    s.symbols = m.instruments.size();
    s.waiting = m.waiting.size();
    s.connections = static_cast<int>(m.shards.size());
    for (const auto& shard : m.shards)
        s.open += !shard->open.empty();
    if (m.books) {
        s.usable = m.books->usable_count();
        s.gaps = m.books->gaps();
        s.duplicates = m.books->duplicates();
    }
    return s;
}
const std::vector<core::Instrument>& DepthRecorder::instruments() const {
    return impl_->instruments;
}
const DepthRecorder::Books* DepthRecorder::books() const {
    return impl_->books ? &*impl_->books : nullptr;
}

} // namespace quant::mdbench

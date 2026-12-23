#include "replay.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <openssl/evp.h>

#include "json_parsers.hpp"
#include "quant/core/clock.hpp"
#include "quant/core/histogram.hpp"
#include "quant/core/recfile.hpp"
#include "quant/md/bar_sequence.hpp"
#include "quant/md/staleness.hpp"
#include "quant/venues/binance/parser.hpp"
#include "quant/venues/hyperliquid/parse.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"
#include "quant/venues/uniswap_v3/gateway.hpp"

namespace quant::mdbench {

using core::mono_now_ns;
using core::Msg;

Recording load(const std::vector<std::filesystem::path>& files) {
    Recording rec;
    for (const auto& path : files) {
        core::RecReader reader(path);
        if (reader.header().kind != core::RecKind::Raw)
            throw std::runtime_error(path.string() + "：不是原始帧文件");
        auto& block = rec.storage.emplace_back(std::make_unique<char[]>(reader.size()));
        std::size_t used = 0;
        while (const auto f = reader.next_raw()) {
            char* at = block.get() + used;
            std::copy(f->bytes.begin(), f->bytes.end(), at);
            used += f->bytes.size();
            rec.frames.push_back({f->recv_ts, f->conn, {at, f->bytes.size()}});
        }
        rec.bytes += used;
        rec.tail_bytes += reader.size() - reader.offset();
    }
    if (rec.frames.empty())
        throw std::runtime_error("一帧都没有");
    return rec;
}

void keep_first(Recording& rec, std::int64_t ns) {
    const std::int64_t end = rec.frames.at(0).recv_ts + ns;
    rec.frames.erase(
        std::ranges::find_if(rec.frames, [&](const Frame& f) { return f.recv_ts > end; }),
        rec.frames.end());
    rec.bytes = 0;
    for (const Frame& f : rec.frames)
        rec.bytes += f.bytes.size();
}

// ---- 摘要 ----

struct Digest::Impl {
    std::unique_ptr<EVP_MD_CTX, void (*)(EVP_MD_CTX*)> ctx{EVP_MD_CTX_new(), EVP_MD_CTX_free};
};
Digest::Digest() : impl_(std::make_unique<Impl>()) {
    if (EVP_DigestInit_ex(impl_->ctx.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("sha256 初始化失败");
}
Digest::~Digest() = default;
void Digest::add(const void* data, std::size_t size) {
    if (EVP_DigestUpdate(impl_->ctx.get(), data, size) != 1)
        throw std::runtime_error("sha256 计算失败");
}
void Digest::add(const Msg& msg) {
    const auto type = static_cast<std::uint32_t>(msg.index());
    add(&type, sizeof type);
    // 消息都没有隐式填充（msg.hpp 用断言钉死了），字节相同就是每个字段都相同
    std::visit([this](const auto& m) { add(&m, sizeof m); }, msg);
}
std::string Digest::hex() {
    std::array<unsigned char, EVP_MAX_MD_SIZE> md{};
    unsigned int n = 0;
    if (EVP_DigestFinal_ex(impl_->ctx.get(), md.data(), &n) != 1)
        throw std::runtime_error("sha256 计算失败");
    std::string out;
    for (unsigned int i = 0; i < n; ++i) {
        constexpr char kDigits[] = "0123456789abcdef";
        out += kDigits[md[i] >> 4];
        out += kDigits[md[i] & 15];
    }
    return out;
}

// ---- 量 ----

namespace {

// 时钟相邻两次读数之间最小的非零差。
std::int64_t clock_step() {
    std::int64_t best = 1'000'000'000;
    for (int i = 0; i < 10'000; ++i) {
        const std::int64_t a = mono_now_ns();
        std::int64_t b = a;
        while (b == a)
            b = mono_now_ns();
        best = std::min(best, b - a);
    }
    return best;
}

std::string digest_pass(const Recording& rec, Pipeline& p, Report* report) {
    Digest digest;
    std::vector<Msg> out;
    for (std::size_t i = 0; i < rec.frames.size(); ++i) {
        out.clear();
        if (p.feed(rec.frames[i], out)) {
            p.describe(digest);
        } else {
            digest.add("bad", 3); // 哪几帧失败也是结果的一部分
            if (report && report->failures++ == 0)
                report->first_error = "第 " + std::to_string(i + 1) + " 帧：" + p.error;
        }
        for (const Msg& m : out) {
            digest.add(m);
            if (report) {
                ++report->messages;
                ++report->by_type[m.index()];
            }
        }
    }
    p.finish(digest);
    return digest.hex();
}

} // namespace

Report measure(const Recording& rec, const MakePipeline& make, int rounds) {
    if (rounds <= 0)
        throw std::invalid_argument("轮数要大于 0");
    Report r{.frames = rec.frames.size(), .bytes = rec.bytes};
    r.rounds = rounds;
    r.clock_step = clock_step();
    {
        const auto p = make();
        r.digest = digest_pass(rec, *p, &r);
        r.notes = p->notes();
    }

    // 每轮都用新的解析器：它们有状态，接着上一轮喂，后面的帧会被当成重复的。
    std::vector<std::int64_t> took;
    std::vector<Msg> out;
    for (int i = 0; i < rounds; ++i) {
        const auto p = make();
        const std::int64_t begin = mono_now_ns();
        for (const Frame& f : rec.frames) {
            out.clear();
            p->feed(f, out);
        }
        took.push_back(std::max<std::int64_t>(mono_now_ns() - begin, 1));
    }
    std::ranges::sort(took);
    const auto rate = [&](std::int64_t ns) {
        return static_cast<double>(rec.frames.size()) * 1e9 / static_cast<double>(ns);
    };
    const std::int64_t median = took[took.size() / 2];
    r.timing = {.frames_per_second = rate(median),
                .slowest = rate(took.back()),
                .fastest = rate(took.front()),
                .megabytes_per_second =
                    static_cast<double>(rec.bytes) * 1e3 / static_cast<double>(median),
                .mean_ns = static_cast<double>(median) / static_cast<double>(rec.frames.size())};

    core::Histogram hist;
    for (int i = 0; i < rounds; ++i) {
        const auto p = make();
        for (const Frame& f : rec.frames) {
            out.clear();
            const std::int64_t begin = mono_now_ns();
            p->feed(f, out);
            hist.record(mono_now_ns() - begin);
        }
    }
    r.samples = hist.count();
    r.p50 = hist.quantile(0.5);
    r.p99 = hist.quantile(0.99);
    r.p999 = hist.quantile(0.999);
    r.max = hist.max();

    const auto p = make();
    if (digest_pass(rec, *p, nullptr) != r.digest)
        throw std::runtime_error("同一份帧两次解析的结果不同");
    return r;
}

// ---- 三家行情 ----

namespace {

std::vector<std::uint32_t> ids(const std::vector<core::Instrument>& instruments) {
    std::vector<std::uint32_t> out;
    for (const auto& i : instruments)
        out.push_back(i.id);
    return out;
}

// 三家共用的：K 线排序去重、陈旧检测。和网关里一样，时间换成帧的收到时间。
class MarketBase : public Pipeline {
protected:
    explicit MarketBase(const MarketOptions& o) : options_(o) {}

    void begin(std::int64_t recv_ts, std::vector<Msg>& out) {
        if (staleness_)
            return;
        staleness_.emplace(options_.venue, ids(options_.instruments), recv_ts);
        staleness_->set_connected(true, recv_ts, status_);
        flush(out);
    }
    void bbo(const core::Bbo& b, std::vector<Msg>& out) {
        out.emplace_back(b);
        staleness_->on_bbo(b.instrument_id, b.recv_ts, status_);
        flush(out);
    }
    void bar(const core::Kline& k, std::vector<Msg>& out) {
        out.emplace_back(k);
        staleness_->on_kline(k.instrument_id, k.open_time_ns, k.recv_ts, status_);
        flush(out);
    }

    MarketOptions options_;

private:
    void flush(std::vector<Msg>& out) {
        out.insert(out.end(), status_.begin(), status_.end());
        status_.clear();
    }
    std::optional<md::Staleness> staleness_;
    std::vector<core::MdStatus> status_;
};

class Binance final : public MarketBase {
public:
    explicit Binance(const MarketOptions& o) : MarketBase(o), simd_(o.instruments) {
        if (o.json == Json::Nlohmann)
            other_.emplace(o.instruments);
        for (const auto& i : o.instruments)
            bars_.emplace(i.id, md::BarSequence(i.id));
    }
    bool feed(const Frame& f, std::vector<Msg>& out) override {
        begin(f.recv_ts, out);
        Msg msg;
        try {
            if (!(other_ ? other_->parse(f.bytes, f.recv_ts, msg)
                         : simd_.parse(f.bytes, f.recv_ts, msg)))
                return true;
        } catch (const venues::binance::ParseError& e) {
            error = e.what();
            return false;
        }
        if (const auto* k = std::get_if<core::Kline>(&msg)) {
            ready_.clear();
            held_ += bars_.at(k->instrument_id).push(*k, ready_) == md::BarSequence::Result::Held;
            for (const auto& x : ready_)
                bar(x, out);
        } else if (const auto* b = std::get_if<core::Bbo>(&msg)) {
            // 换连接时两条连接都有数据，慢的那条不能把盘口往回拨
            std::int64_t& last = last_bbo_[b->instrument_id];
            if (b->exch_ts >= last) {
                last = b->exch_ts;
                bbo(*b, out);
            }
        } else {
            out.push_back(msg);
        }
        return true;
    }
    std::vector<std::string> notes() const override {
        if (held_ == 0)
            return {};
        return {std::to_string(held_) +
                " 根 K 线前面有洞，没有放出来：录制时断过线，缺的那几根是 REST 补的，不在原始帧里"};
    }

private:
    venues::binance::FrameParser simd_;
    std::optional<NlohmannBinance> other_;
    std::map<std::uint32_t, md::BarSequence> bars_;
    std::map<std::uint32_t, std::int64_t> last_bbo_;
    std::vector<core::Kline> ready_;
    std::size_t held_ = 0;
};

class Hyperliquid final : public MarketBase {
public:
    explicit Hyperliquid(const MarketOptions& o) : MarketBase(o), simd_(o.instruments) {
        if (o.json == Json::Nlohmann)
            other_.emplace(o.instruments);
    }
    bool feed(const Frame& f, std::vector<Msg>& out) override {
        using Kind = venues::hyperliquid::MarketFrame::Kind;
        begin(f.recv_ts, out);
        venues::hyperliquid::MarketFrame m;
        try {
            m = other_ ? other_->parse(f.recv_ts, f.bytes) : simd_.parse(f.recv_ts, f.bytes);
        } catch (const venues::hyperliquid::ParseError& e) {
            error = e.what();
            return false;
        }
        // 推送里的 K 线都还没收盘，线上只拿来核对，不往外发（收盘的线来自 REST），
        // 所以不过 BarSequence 和陈旧检测；仍然放进结果里，摘要才管得到它
        if (m.kind == Kind::Bbo)
            bbo(std::get<core::Bbo>(m.msg), out);
        else if (m.kind == Kind::Funding || m.kind == Kind::Candle)
            out.push_back(m.msg);
        return true;
    }

private:
    venues::hyperliquid::MarketParser simd_;
    std::optional<NlohmannHyperliquid> other_;
};

class Uniswap final : public MarketBase {
public:
    explicit Uniswap(const MarketOptions& o)
        : MarketBase(o), feed_({.instrument = o.instruments.front(),
                                .pool = venues::uniswap_v3::Config{}.pool,
                                .bars_from_ns = o.bars_from_ns,
                                .confirmations = venues::uniswap_v3::Config{}.confirmations,
                                .log_chunk = venues::uniswap_v3::Config{}.log_chunk}) {}
    bool feed(const Frame& f, std::vector<Msg>& out) override {
        begin(f.recv_ts, out);
        got_.clear();
        bool ok = true;
        try {
            feed_.on_frame(f.recv_ts, f.bytes, got_);
        } catch (const venues::uniswap_v3::NodeError& e) {
            error = e.what();
            ok = false; // 抛出之前给的消息仍然有效
        }
        for (const Msg& m : got_) {
            if (const auto* b = std::get_if<core::Bbo>(&m))
                bbo(*b, out);
            else
                bar(std::get<core::Kline>(m), out); // 里面已经过了 BarSequence
        }
        return ok;
    }
    std::vector<std::string> notes() const override {
        return {"从头重新对过 " + std::to_string(feed_.resets()) + " 次"};
    }

private:
    venues::uniswap_v3::Feed feed_;
    std::vector<Msg> got_;
};

} // namespace

MakePipeline market_pipeline(MarketOptions options) {
    if (options.instruments.empty())
        throw std::invalid_argument("品种表里没有这个场所的品种");
    switch (options.venue) {
    case core::Venue::BinanceUm:
        return [options] { return std::make_unique<Binance>(options); };
    case core::Venue::Hyperliquid:
        return [options] { return std::make_unique<Hyperliquid>(options); };
    case core::Venue::UniswapV3Arb:
        if (options.json != Json::Simdjson)
            throw std::invalid_argument("Uniswap 只有 simdjson 一种解析");
        if (options.instruments.size() != 1)
            throw std::invalid_argument("Uniswap 一次只能一个池子");
        if (options.bars_from_ns <= 0 || options.bars_from_ns % md::kMinuteNs != 0)
            throw std::invalid_argument("Uniswap 要给录制时 K 线的起点（整分钟，UTC 纳秒）");
        return [options] { return std::make_unique<Uniswap>(options); };
    case core::Venue::None:
        break;
    }
    throw std::invalid_argument("不认识的场所");
}

} // namespace quant::mdbench

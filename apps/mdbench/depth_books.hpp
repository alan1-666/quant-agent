#pragma once

// 练习项 X3：币安 U 本位全市场的 L2 盘口。只录制、只量性能，不进交易决策。
//
// 这里是不碰网络的部分：解析增量和快照，每个品种一份 md::BookSync。连接、限频排队、写文件在
// depth_recorder.hpp。录下来的文件按顺序喂回这里，得到的盘口和当时一样。
//
// 录制文件里有三种帧：
//   {"symbols":[["BTCUSDT",2,3,10],…]}       品种表：代码、价格小数位、数量小数位、最小价格变动。
//                                            每个文件的第一条
//   {"snapshot":"BTCUSDT","data":{…}}        REST 快照的应答原文，外面包一层写明是哪个品种
//   {"stream":"btcusdt@depth@100ms","data":{…}}   推送的原文

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "quant/core/refdata.hpp"
#include "quant/md/book.hpp"
#include "quant/md/book_sync.hpp"
#include "replay.hpp"

namespace quant::mdbench {

struct DepthError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// /fapi/v1/exchangeInfo 里正在交易的全部永续（含股票类的永续）。编号从 1 起按出现的顺序给，
// 只在这次运行里有意义。费率不在这个接口里，是 0。
std::vector<core::Instrument> parse_exchange_info(std::string_view body);

std::string symbols_frame(const std::vector<core::Instrument>& instruments);
std::vector<core::Instrument> parse_symbols_frame(std::string_view frame);
std::string snapshot_frame(const std::string& symbol, std::string_view body);

// 一条增量或一份快照。bids、asks 反复使用，不重新分配。
struct DepthFrame {
    enum class Kind { Update, Snapshot, Other } kind{}; // Other：订阅的应答
    std::size_t symbol{};                               // 品种表里的下标
    std::int64_t event_ms{};                            // 增量才有，没有的都是 0
    std::int64_t first_id{}, last_id{}, prev_id{};      // 快照只有 last_id
    std::vector<md::Level> bids, asks;

    md::DepthUpdate update() const { return {first_id, last_id, prev_id, bids, asks}; }
    md::DepthSnapshot snapshot() const { return {last_id, bids, asks}; }
};

class DepthParser {
public:
    explicit DepthParser(const std::vector<core::Instrument>& instruments,
                         Json json = Json::Simdjson);
    ~DepthParser();
    // 格式不对、没有登记的品种、负的价格或数量，抛 DepthError。
    void parse(std::string_view frame, DepthFrame& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 全部品种的盘口。
template <class Book> class DepthBooks {
public:
    using Sync = md::BookSync<Book>;
    using MakeBook = std::function<Book(const core::Instrument&)>;

    DepthBooks(const std::vector<core::Instrument>& instruments, const MakeBook& make) {
        for (const auto& in : instruments)
            symbols_.push_back({.sync = Sync(make(in))});
    }

    enum class Applied {
        Duplicate, // 换连接时两条连接都推，这一条已经有了
        Updated,   // 收下了；能不能用看 usable
        NeedSnapshot,
    };

    Applied on_update(const DepthFrame& f) {
        Symbol& s = symbols_[f.symbol];
        // 编号变小、时间却更新的不是重复，是对方的编号重新开始了：照常往下走，pu 对不上，会重新同步
        if (f.last_id <= s.last_id && f.event_ms <= s.last_ms) {
            ++duplicates_;
            return Applied::Duplicate;
        }
        s.last_id = f.last_id;
        s.last_ms = f.event_ms;
        guard(s, [&] { s.sync.on_update(f.update()); });
        if (s.sync.state() == Sync::State::Synced)
            s.offline = false;
        return result(s);
    }
    Applied on_snapshot(const DepthFrame& f) {
        Symbol& s = symbols_[f.symbol];
        guard(s, [&] { s.sync.on_snapshot(f.snapshot()); });
        return result(s);
    }

    // 连接断了。盘口先不扔：重连后第一条增量的 pu
    // 要是正好接得上，说明中间没丢，不用花权重重取快照。
    void set_offline(std::size_t symbol) { symbols_[symbol].offline = true; }
    // 只留最新的一条增量。排队等快照的品种用，免得几百个品种各存几千条把内存占满。
    void forget(std::size_t symbol) { symbols_[symbol].sync.reset(); }

    // 盘口现在能不能信：同步着，而且断线之后已经用新的增量核对过。
    bool usable(std::size_t symbol) const {
        const Symbol& s = symbols_[symbol];
        return !s.offline && s.sync.state() == Sync::State::Synced;
    }
    std::size_t usable_count() const {
        std::size_t n = 0;
        for (std::size_t i = 0; i < symbols_.size(); ++i)
            n += usable(i);
        return n;
    }
    std::size_t size() const { return symbols_.size(); }
    const Book& book(std::size_t symbol) const { return symbols_[symbol].sync.book(); }
    std::int64_t last_id(std::size_t symbol) const { return symbols_[symbol].last_id; }
    typename Sync::State state(std::size_t symbol) const { return symbols_[symbol].sync.state(); }
    std::uint64_t gaps() const {
        std::uint64_t n = 0;
        for (const auto& s : symbols_)
            n += s.sync.gaps();
        return n;
    }
    std::uint64_t duplicates() const { return duplicates_; }
    std::uint64_t rejected() const { return rejected_; } // 盘口结构不收的（比如价格跨度太大）
    const std::string& reject_reason() const { return reject_reason_; }

private:
    struct Symbol {
        Sync sync;
        std::int64_t last_id = 0, last_ms = 0; // 最近收下的一条增量
        bool offline = false;
    };

    // 抛异常时盘口可能只改了一半，按约定清掉重来。
    template <class F> void guard(Symbol& s, F f) {
        try {
            f();
        } catch (const std::logic_error& e) { // invalid_argument、length_error
            ++rejected_;
            reject_reason_ = e.what();
            s.sync.reset();
        }
    }
    static Applied result(const Symbol& s) {
        return s.sync.state() == Sync::State::NeedSnapshot ? Applied::NeedSnapshot
                                                           : Applied::Updated;
    }

    std::vector<Symbol> symbols_;
    std::uint64_t duplicates_ = 0, rejected_ = 0;
    std::string reject_reason_;
};

enum class BookKind { Map, Vector, Ladder };

struct DepthOptions {
    BookKind book = BookKind::Vector;
    Json json = Json::Simdjson;
    bool parse_only = false; // 只解析，不更新盘口。两次相减就是盘口的开销
};
// 品种表从第一帧读。摘要包括每一帧解析出的编号和各档，再加上最后全部盘口的内容。只算最后的盘口不够：
// 中间某一档解析错了，只要它后来又变过，最后就看不出来。
MakePipeline depth_pipeline(const Recording& rec, DepthOptions options);

// 合成的全市场：把录下的每个品种复制成 copies 份，改掉代码，按原来的先后交错排。
// 真的全市场没有录过，这只能用来看品种多了以后（盘口放不进缓存）吞吐掉多少。
Recording clone_symbols(const Recording& rec, int copies);

} // namespace quant::mdbench

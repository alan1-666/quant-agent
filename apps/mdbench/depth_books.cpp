#include "depth_books.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <simdjson.h>

#include "quant/core/fixed.hpp"

namespace quant::mdbench {

using core::Instrument;
using nlohmann::json;
namespace ondemand = simdjson::ondemand;

namespace {

[[noreturn]] void bad(const std::string& what) {
    throw DepthError("盘口数据不对：" + what);
}

md::Level level(std::string_view price, std::string_view qty, const Instrument& in) {
    const auto p = core::parse_fixed(price, in.price_exp), q = core::parse_fixed(qty, in.qty_exp);
    if (!p || !q || *p <= 0 || *q < 0)
        bad(in.symbol + " 的价格或数量");
    return {*p, *q};
}

template <class F> auto cold(const char* what, F f) {
    try {
        return f();
    } catch (const json::exception& e) {
        bad(std::string(what) + "（json 错误 " + std::to_string(e.id) + "）");
    }
}

} // namespace

// ---- 冷路径：品种表 ----

std::vector<Instrument> parse_exchange_info(std::string_view body) {
    return cold("品种信息", [&] {
        std::vector<Instrument> out;
        const json root = json::parse(body); // 不能写进 for 里：临时对象在循环开始前就没了
        for (const json& s : root.at("symbols")) {
            const auto type = s.at("contractType").get<std::string>();
            if ((type != "PERPETUAL" && type != "TRADIFI_PERPETUAL") || s.at("status") != "TRADING")
                continue;
            Instrument in;
            in.id = static_cast<std::uint32_t>(out.size() + 1);
            in.venue = core::to_string(core::Venue::BinanceUm);
            in.symbol = s.at("symbol").get<std::string>();
            in.kind = core::Kind::Perp;
            in.price_exp = s.at("pricePrecision").get<int>();
            in.qty_exp = s.at("quantityPrecision").get<int>();
            for (const json& f : s.at("filters")) {
                const auto value = [&](const char* key, int exp) {
                    const auto v = core::parse_fixed(f.at(key).get<std::string>(), exp);
                    if (!v || *v <= 0)
                        bad(in.symbol + " 的 " + key);
                    return *v;
                };
                const auto kind = f.at("filterType").get<std::string>();
                if (kind == "PRICE_FILTER")
                    in.tick = value("tickSize", in.price_exp);
                else if (kind == "LOT_SIZE")
                    in.lot = value("stepSize", in.qty_exp);
                else if (kind == "MIN_NOTIONAL")
                    in.min_notional = value("notional", core::kMoneyExp);
            }
            if (in.tick == 0 || in.lot == 0 || in.min_notional == 0)
                bad(in.symbol + " 的交易规则不全");
            out.push_back(std::move(in));
        }
        return out;
    });
}

std::string symbols_frame(const std::vector<Instrument>& instruments) {
    json rows = json::array();
    for (const auto& in : instruments)
        rows.push_back({in.symbol, in.price_exp, in.qty_exp, in.tick});
    return json{{"symbols", std::move(rows)}}.dump();
}

std::vector<Instrument> parse_symbols_frame(std::string_view frame) {
    return cold("品种表", [&] {
        std::vector<Instrument> out;
        const json root = json::parse(frame);
        for (const json& r : root.at("symbols")) {
            Instrument in;
            in.id = static_cast<std::uint32_t>(out.size() + 1);
            in.symbol = r.at(0).get<std::string>();
            in.price_exp = r.at(1).get<int>();
            in.qty_exp = r.at(2).get<int>();
            in.tick = r.at(3).get<std::int64_t>();
            if (in.price_exp < 0 || in.price_exp > core::kMaxExp || in.qty_exp < 0 ||
                in.qty_exp > core::kMaxExp || in.tick <= 0)
                bad("品种表里 " + in.symbol + " 的精度");
            out.push_back(std::move(in));
        }
        return out;
    });
}

std::string snapshot_frame(const std::string& symbol, std::string_view body) {
    return "{\"snapshot\":" + json(symbol).dump() + ",\"data\":" + std::string(body) + "}";
}

// ---- 热路径：增量 ----

struct DepthParser::Impl {
    std::vector<Instrument> instruments;
    std::map<std::string, std::size_t, std::less<>> index;
    Json library;
    ondemand::parser parser;
    std::string buffer; // simdjson 要求内容后面留一段可读的空间，所以拷一份

    std::size_t find(std::string_view symbol) const {
        const auto it = index.find(symbol);
        if (it == index.end())
            bad("没有登记的品种");
        return it->second;
    }

    void levels(ondemand::array rows, const Instrument& in, std::vector<md::Level>& out) {
        for (ondemand::array row : rows) {
            std::array<std::string_view, 2> cell;
            std::size_t n = 0;
            for (std::string_view text : row) {
                if (n == cell.size())
                    bad("一档不是两个数");
                cell[n++] = text;
            }
            if (n != cell.size())
                bad("一档不是两个数");
            out.push_back(level(cell[0], cell[1], in));
        }
    }

    // 字段按币安给的顺序取：On-Demand 只往前走，顺着取不用回头重扫。
    void with_simdjson(std::string_view frame, DepthFrame& out) {
        buffer.assign(frame);
        buffer.append(simdjson::SIMDJSON_PADDING, '\0');
        ondemand::document doc = parser.iterate(buffer.data(), frame.size(), buffer.size());
        ondemand::object root = doc.get_object();
        std::string_view name;
        const bool snapshot = root["snapshot"].get_string().get(name) == simdjson::SUCCESS;
        ondemand::object data;
        if (root["data"].get_object().get(data) != simdjson::SUCCESS) {
            if (!root["result"].is_null())
                bad("认不出的帧");
            out.kind = DepthFrame::Kind::Other;
            return;
        }
        if (snapshot) {
            out.kind = DepthFrame::Kind::Snapshot;
            out.symbol = find(name);
            out.last_id = data["lastUpdateId"].get_int64();
        } else {
            out.kind = DepthFrame::Kind::Update;
            if (std::string_view(data["e"].get_string()) != "depthUpdate")
                bad("不是增量深度");
            out.event_ms = data["E"].get_int64();
            out.symbol = find(data["s"].get_string());
            out.first_id = data["U"].get_int64();
            out.last_id = data["u"].get_int64();
            out.prev_id = data["pu"].get_int64();
        }
        const Instrument& in = instruments[out.symbol];
        levels(data[snapshot ? "bids" : "b"].get_array(), in, out.bids);
        levels(data[snapshot ? "asks" : "a"].get_array(), in, out.asks);
    }

    static std::int64_t integer(const json& j, const char* key) {
        const json& v = j.at(key);
        if (!v.is_number_integer())
            bad(key);
        return v.get<std::int64_t>();
    }
    static void json_levels(const json& rows, const Instrument& in, std::vector<md::Level>& out) {
        for (const json& row : rows) {
            if (row.size() != 2)
                bad("一档不是两个数");
            out.push_back(level(row[0].get_ref<const std::string&>(),
                                row[1].get_ref<const std::string&>(), in));
        }
    }
    void with_nlohmann(std::string_view frame, DepthFrame& out) const {
        const json root = json::parse(frame);
        const auto data = root.find("data");
        if (data == root.end()) {
            if (!root.at("result").is_null())
                bad("认不出的帧");
            out.kind = DepthFrame::Kind::Other;
            return;
        }
        const auto name = root.find("snapshot");
        const bool snapshot = name != root.end();
        if (snapshot) {
            out.kind = DepthFrame::Kind::Snapshot;
            out.symbol = find(name->get_ref<const std::string&>());
            out.last_id = integer(*data, "lastUpdateId");
        } else {
            out.kind = DepthFrame::Kind::Update;
            if (data->at("e") != "depthUpdate")
                bad("不是增量深度");
            out.event_ms = integer(*data, "E");
            out.symbol = find(data->at("s").get_ref<const std::string&>());
            out.first_id = integer(*data, "U");
            out.last_id = integer(*data, "u");
            out.prev_id = integer(*data, "pu");
        }
        const Instrument& in = instruments[out.symbol];
        json_levels(data->at(snapshot ? "bids" : "b"), in, out.bids);
        json_levels(data->at(snapshot ? "asks" : "a"), in, out.asks);
    }
};

DepthParser::DepthParser(const std::vector<Instrument>& instruments, Json library)
    : impl_(std::make_unique<Impl>()) {
    impl_->instruments = instruments;
    impl_->library = library;
    for (std::size_t i = 0; i < instruments.size(); ++i)
        if (!impl_->index.emplace(instruments[i].symbol, i).second)
            bad("品种重复 " + instruments[i].symbol);
}
DepthParser::~DepthParser() = default;

void DepthParser::parse(std::string_view frame, DepthFrame& out) {
    // out 是反复用的：上一帧的编号和各档不能留到这一帧里来
    out.symbol = 0;
    out.event_ms = out.first_id = out.last_id = out.prev_id = 0;
    out.bids.clear();
    out.asks.clear();
    try {
        if (impl_->library == Json::Simdjson)
            impl_->with_simdjson(frame, out);
        else
            impl_->with_nlohmann(frame, out);
    } catch (const simdjson::simdjson_error& e) {
        bad(e.what());
    } catch (const json::exception& e) {
        bad("json 错误 " + std::to_string(e.id));
    }
}

// ---- 重放 ----

namespace {

// 按下标的数组不能用品种表里的最小价格变动：币安会改它，改之前挂的旧单还留在盘口里，
// 价格不是新值的整数倍（2026-12-24 真的录到过）。只能按价格的最小单位来，格子多出一大截。
template <class Book> Book make_book(const Instrument&) {
    if constexpr (std::is_same_v<Book, md::LadderBook>)
        return Book(1);
    else
        return Book{};
}

template <class Book> class Depth final : public Pipeline {
public:
    Depth(const std::vector<Instrument>& instruments, DepthOptions o)
        : options_(o), parser_(instruments, o.json), books_(instruments, make_book<Book>) {}

    bool feed(const Frame& f, std::vector<core::Msg>&) override {
        if (f.bytes.starts_with("{\"symbols\"")) // 每个小时的文件开头都有一份，开始时已经读过
            return true;
        try {
            parser_.parse(f.bytes, frame_);
        } catch (const DepthError& e) {
            error = e.what();
            return false;
        }
        levels_ += frame_.bids.size() + frame_.asks.size();
        if (options_.parse_only)
            return true;
        const std::uint64_t rejected = books_.rejected();
        if (frame_.kind == DepthFrame::Kind::Update)
            books_.on_update(frame_);
        else if (frame_.kind == DepthFrame::Kind::Snapshot)
            books_.on_snapshot(frame_);
        if (books_.rejected() != rejected)
            error = books_.reject_reason();
        return books_.rejected() == rejected;
    }

    void describe(Digest& digest) const override {
        const std::array<std::int64_t, 8> head{static_cast<std::int64_t>(frame_.kind),
                                               static_cast<std::int64_t>(frame_.symbol),
                                               frame_.event_ms,
                                               frame_.first_id,
                                               frame_.last_id,
                                               frame_.prev_id,
                                               static_cast<std::int64_t>(frame_.bids.size()),
                                               static_cast<std::int64_t>(frame_.asks.size())};
        digest.add(head.data(), sizeof head);
        for (const auto* side : {&frame_.bids, &frame_.asks})
            digest.add(side->data(), side->size() * sizeof(md::Level));
    }
    void finish(Digest& digest) override {
        std::vector<md::Level> levels;
        for (std::size_t i = 0; i < books_.size(); ++i)
            for (const auto side : {core::Side::Buy, core::Side::Sell}) {
                books_.book(i).top(side, books_.book(i).size(side), levels);
                digest.add(levels.data(), levels.size() * sizeof(md::Level));
            }
    }
    std::vector<std::string> notes() const override {
        if (options_.parse_only)
            return {"只解析，共 " + std::to_string(levels_) + " 档"};
        return {std::to_string(books_.size()) + " 个品种，最后同步着的 " +
                    std::to_string(books_.usable_count()) + " 个",
                "共 " + std::to_string(levels_) + " 档变化（含快照），断过 " +
                    std::to_string(books_.gaps()) + " 次，重复 " +
                    std::to_string(books_.duplicates()) + " 条"};
    }

private:
    DepthOptions options_;
    DepthParser parser_;
    DepthBooks<Book> books_;
    DepthFrame frame_;
    std::size_t levels_ = 0;
};

} // namespace

MakePipeline depth_pipeline(const Recording& rec, DepthOptions options) {
    const auto instruments = parse_symbols_frame(rec.frames.at(0).bytes);
    const std::string table(rec.frames[0].bytes);
    for (const Frame& f : rec.frames)
        if (f.bytes.starts_with("{\"symbols\"") && f.bytes != table)
            throw DepthError("这几个文件的品种表不一样，不是同一次录制");
    return [instruments, options]() -> std::unique_ptr<Pipeline> {
        switch (options.book) {
        case BookKind::Map:
            return std::make_unique<Depth<md::MapBook>>(instruments, options);
        case BookKind::Vector:
            return std::make_unique<Depth<md::VectorBook>>(instruments, options);
        case BookKind::Ladder:
            break;
        }
        return std::make_unique<Depth<md::LadderBook>>(instruments, options);
    };
}

Recording clone_symbols(const Recording& rec, int copies) {
    if (copies <= 0)
        throw std::invalid_argument("份数要大于 0");
    const auto instruments = parse_symbols_frame(rec.frames.at(0).bytes);
    std::vector<Instrument> all;
    for (int c = 0; c < copies; ++c)
        for (Instrument in : instruments) {
            in.symbol += "_" + std::to_string(c);
            all.push_back(std::move(in));
        }
    Recording out;
    const auto add = [&](const Frame& like, const std::string& text) {
        auto& block = out.storage.emplace_back(std::make_unique<char[]>(text.size()));
        std::copy(text.begin(), text.end(), block.get());
        out.frames.push_back({like.recv_ts, like.conn, {block.get(), text.size()}});
        out.bytes += text.size();
    };
    add(rec.frames[0], symbols_frame(all));
    DepthParser parser(instruments);
    DepthFrame parsed;
    for (const Frame& f : rec.frames) {
        if (f.bytes.starts_with("{\"symbols\""))
            continue;
        parser.parse(f.bytes, parsed);
        if (parsed.kind == DepthFrame::Kind::Other)
            continue;
        const std::string name = "\"" + instruments[parsed.symbol].symbol + "\"";
        const std::size_t at = f.bytes.find(name);
        if (at == f.bytes.npos)
            throw DepthError("帧里找不到品种代码");
        for (int c = 0; c < copies; ++c) {
            std::string text(f.bytes);
            text.insert(at + name.size() - 1, "_" + std::to_string(c));
            add(f, text);
        }
    }
    return out;
}

} // namespace quant::mdbench

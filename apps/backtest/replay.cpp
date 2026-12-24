#include "replay.hpp"

#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "quant/core/colfile.hpp"
#include "quant/wasm/strategy_module.hpp"

namespace quant::backtest {
namespace {

std::string hex(const wasm::Sha256& digest) {
    std::string out;
    for (auto b : digest) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}

} // namespace

ReplayResult replay(const std::filesystem::path& strategy, const std::filesystem::path& log,
                    const std::filesystem::path& refdata) {
    std::ifstream in(strategy, std::ios::binary);
    if (!in)
        throw std::runtime_error("打不开策略模块 " + strategy.string());
    std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};

    wasm::InputLogReader reader(log);
    ReplayResult r;
    r.header = reader.header();
    if (r.header.abi_version != wasm::layout::kAbiVersion)
        throw std::runtime_error("日志的约定版本是 " + std::to_string(r.header.abi_version) +
                                 "，这个程序是 " + std::to_string(wasm::layout::kAbiVersion));
    if (auto mine = wasm::sha256(bytes); mine != r.header.wasm_sha256)
        throw std::runtime_error("日志不是这个 .wasm 写的：日志里的 sha256 是 " +
                                 hex(r.header.wasm_sha256) + "，这个文件是 " + hex(mine));

    std::optional<wasm::StrategyModule> module;
    std::vector<wasm::layout::BarInput> bars;
    while (reader.next()) {
        auto input = reader.input();
        if (reader.is_boot()) {
            module.emplace(bytes); // 重启后策略从零开始，重放也一样
            r.rolling = module->spec().rolling;
            ++r.boots;
            continue;
        }
        if (!module)
            throw std::runtime_error("日志里没有重启标记，或者策略出错之后还有输入：第 " +
                                     std::to_string(r.calls.size() + 1) + " 次调用");
        wasm::layout::InputHeader header{};
        if (input.size() >= sizeof(header))
            std::memcpy(&header, input.data(), sizeof(header));
        if (input.size() != sizeof(header) + header.n_bars * sizeof(wasm::layout::BarInput) ||
            (header.flags & ~wasm::layout::kFlagWarmup) != 0)
            throw std::runtime_error("第 " + std::to_string(r.calls.size() + 1) +
                                     " 次调用的输入不符合约定");
        bars.resize(header.n_bars);
        if (!bars.empty())
            std::memcpy(bars.data(), input.data() + sizeof(header), input.size() - sizeof(header));

        bool warmup = (header.flags & wasm::layout::kFlagWarmup) != 0;
        auto& call = r.calls.emplace_back(ReplayResult::Call{
            header.now_ns, static_cast<std::int64_t>(r.boots), warmup ? 1 : 0, 0});
        try {
            auto targets = module->on_bar(header.now_ns, bars, warmup);
            if (warmup)
                continue;
            call.n_targets = static_cast<std::int64_t>(targets.size());
            for (const auto& t : targets)
                r.targets.push_back({header.now_ns, t.instrument_id, t.weight});
        } catch (const wasm::StrategyError& e) {
            call.n_targets = -1;
            r.traps.push_back({header.now_ns, e.what()});
            module.reset();
        }
    }
    r.tail_bytes = reader.tail_bytes();
    if (r.rolling && !refdata.empty())
        for (const auto& i : core::load_refdata(refdata.string()))
            if (!i.members.empty())
                r.members[i.id] = i.members;
    return r;
}

void write(const ReplayResult& r, const std::filesystem::path& out) {
    using I64 = std::vector<std::int64_t>;
    auto add = [](core::DatasetWriter& w, const char* name, const I64& v) {
        w.add(name, std::span<const std::int64_t>(v));
    };
    {
        I64 ts, id;
        std::vector<double> weight;
        for (const auto& t : r.targets) {
            ts.push_back(t.ts_ns);
            id.push_back(t.instrument_id);
            weight.push_back(t.weight);
        }
        core::DatasetWriter w(out / "targets");
        add(w, "ts_ns", ts);
        add(w, "instrument_id", id);
        w.add("weight", std::span<const double>(weight));
        w.finish();
    }
    {
        I64 ts, boot, warmup, n;
        for (const auto& c : r.calls) {
            ts.push_back(c.ts_ns);
            boot.push_back(c.boot);
            warmup.push_back(c.warmup);
            n.push_back(c.n_targets);
        }
        core::DatasetWriter w(out / "calls");
        add(w, "ts_ns", ts);
        add(w, "boot", boot);
        add(w, "warmup", warmup);
        add(w, "n_targets", n);
        w.finish();
    }
    nlohmann::ordered_json doc = {{"strategy_id", r.header.strategy_id},
                                  {"abi_version", r.header.abi_version},
                                  {"wasm_sha256", hex(r.header.wasm_sha256)},
                                  {"boots", r.boots},
                                  {"calls", r.calls.size()},
                                  {"tail_bytes", r.tail_bytes},
                                  {"traps", nlohmann::ordered_json::array()}};
    for (const auto& t : r.traps)
        doc["traps"].push_back({{"ts_ns", t.ts_ns}, {"what", t.what}});
    if (r.rolling) { // 有这一项，对齐测试就知道要看名单。写法和 refdata.json 一样
        doc["members"] = nlohmann::ordered_json::object();
        for (const auto& [id, members] : r.members)
            for (const auto& m : members)
                doc["members"][std::to_string(id)].push_back(
                    {m.start_ns, m.end_ns == INT64_MAX ? nlohmann::ordered_json()
                                                       : nlohmann::ordered_json(m.end_ns)});
    }
    std::ofstream file(out / "replay.json", std::ios::trunc);
    file << doc.dump(2, ' ', false, nlohmann::ordered_json::error_handler_t::replace) << '\n';
    if (!file)
        throw std::runtime_error("写 replay.json 失败");
}

} // namespace quant::backtest

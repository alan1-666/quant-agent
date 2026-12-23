#include "core_engine.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace quant::trader {

using namespace core;
using nlohmann::json;

namespace {

constexpr const char* kEnd = "end\n";

void line(std::string& out, const GatewayCmd& c) {
    char buf[256];
    const OrderRequest& o = c.order;
    std::snprintf(buf, sizeof buf,
                  "cmd t=%lld kind=%u account=%u cl_id=%llu instrument=%u side=%u order=%u "
                  "price=%lld qty=%lld reduce_only=%d\n",
                  static_cast<long long>(c.sent_ns), static_cast<unsigned>(c.kind), c.account_id,
                  static_cast<unsigned long long>(o.cl_id), o.instrument_id,
                  static_cast<unsigned>(o.side), static_cast<unsigned>(o.kind),
                  static_cast<long long>(o.price), static_cast<long long>(o.qty), o.reduce_only);
    out += buf;
}

void line(std::string& out, const risk::CircuitEvent& e) {
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "event t=%lld scope=%u id=%u from=%u to=%u reason=%u value=%lld limit=%lld "
                  "instrument=%u\n",
                  static_cast<long long>(e.ts_ns), static_cast<unsigned>(e.cause.scope), e.scope_id,
                  static_cast<unsigned>(e.from), static_cast<unsigned>(e.to),
                  static_cast<unsigned>(e.cause.reason), static_cast<long long>(e.cause.value),
                  static_cast<long long>(e.cause.limit), e.cause.instrument_id);
    out += buf;
}

std::string stem(const std::string& rec) {
    if (!rec.ends_with(".rec"))
        throw std::runtime_error("核心日志的文件名应该以 .rec 结尾：" + rec);
    return rec.substr(0, rec.size() - 4);
}

} // namespace

CoreEngine::CoreEngine(const Config& config, const SavedState& saved, std::int64_t boot_ns)
    : config_(config), desk_({}) {
    for (const auto& [key, cause] : saved.circuits)
        desk_.circuits().escalate(key.second, cause, boot_ns);
    desk_.circuits().take_events(); // 上次就报过了
    commands_.reserve(64);          // 几个账户碰巧同时出命令时也不用再要内存
}

void CoreEngine::on(const Msg& msg, const AccountSpec* spec) {
    commands_.clear();
    if (spec) {
        const auto* loaded = std::get_if<StrategyStatus>(&msg);
        if (!loaded || loaded->state != StrategyStatus::State::Loaded)
            throw std::logic_error("只有「策略加载了」能带账户");
        desk_.add(make_account(config_, *spec), loaded->ts, commands_);
    }
    desk_.on(msg, commands_);
    events_ = desk_.circuits().take_events();
}

void CoreEngine::output(std::string& out) const {
    for (const auto& e : events_)
        line(out, e);
    for (const auto& c : commands_)
        line(out, c);
}

LineWriter::LineWriter(const std::string& path)
    : path_(path), fd_(::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)) {
    if (fd_ < 0)
        throw std::runtime_error("打不开 " + path + "：" + std::system_category().message(errno));
    buffer_.reserve(16 * 1024); // 一个 Tick 之内的几十行
}

LineWriter::~LineWriter() {
    try {
        flush();
    } catch (const std::exception& e) {
        log("io", e.what());
    }
    ::close(fd_);
}

void LineWriter::flush() {
    while (!buffer_.empty()) {
        ssize_t n = ::write(fd_, buffer_.data(), buffer_.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            throw std::runtime_error("写 " + path_ + " 失败：" +
                                     std::system_category().message(errno));
        buffer_.erase(0, static_cast<std::size_t>(n));
    }
}

CoreLog::CoreLog(const std::string& dir, std::int64_t boot_ns, const std::string& build,
                 const Config& config, const SavedState& saved)
    : input_(dir + "/core-" + std::to_string(boot_ns) + ".rec", RecKind::CoreInput, build),
      accounts_(dir + "/core-" + std::to_string(boot_ns) + ".accounts.jsonl"),
      output_(dir + "/core-" + std::to_string(boot_ns) + ".out") {
    accounts_.append(
        json{{"boot_ns", boot_ns}, {"config_sha256", config.sha256}, {"state", to_json(saved)}}
            .dump() +
        "\n");
    accounts_.flush();
}

void CoreLog::account(const AccountSpec& spec) {
    accounts_.append(to_json(spec).dump() + "\n");
    accounts_.flush();
}

void CoreLog::flush() {
    input_.flush();
    output_.flush();
}

void CoreLog::finish() {
    input_.sync();
    output_.append(kEnd);
    output_.flush();
}

ReplayResult replay_core(const Config& config, const std::string& rec, const std::string& build) {
    RecReader reader(rec);
    if (reader.header().kind != RecKind::CoreInput)
        throw std::runtime_error(rec + " 不是核心线程的输入日志");
    if (reader.header().build_hash() != build)
        throw std::runtime_error("日志是另一个构建写的，重放必须用同一个程序：日志里是 " +
                                 std::string(reader.header().build_hash()) + "，现在是 " + build);
    std::istringstream accounts(read_all(stem(rec) + ".accounts.jsonl"));
    std::string text;
    std::getline(accounts, text);
    const json head = json::parse(text);
    if (head.at("config_sha256") != config.sha256)
        throw std::runtime_error("配置或者 refdata 和当时的不一样，重放没有意义");
    CoreEngine engine(config, state_from_json(head.at("state")), head.at("boot_ns"));

    ReplayResult r;
    std::ptrdiff_t lines = 0, written = 0; // 重放出了几行；其中当时一定已经写进文件的有几行
    bool after_tick = false;
    while (auto msg = reader.next()) {
        ++r.messages;
        if (after_tick) // 上一个 Tick 的输出写完了，才会记下这一条输入
            written = lines;
        after_tick = std::holds_alternative<Tick>(*msg);
        std::optional<AccountSpec> spec;
        if (auto* st = std::get_if<StrategyStatus>(&*msg);
            st && st->state == StrategyStatus::State::Loaded &&
            !engine.desk().has(risk::Scope::Strategy, st->strategy_id)) {
            if (!std::getline(accounts, text))
                throw std::runtime_error("账户记录比日志里的「策略加载了」少");
            spec = spec_from_json(json::parse(text));
            if (spec->strategy_id != st->strategy_id)
                throw std::runtime_error("账户记录和日志的顺序对不上");
        }
        engine.on(*msg, spec ? &*spec : nullptr);
        engine.desk().take_unloaded();
        r.commands += engine.commands().size();
        const std::size_t before = r.output.size();
        engine.output(r.output);
        lines += std::count(r.output.begin() + static_cast<std::ptrdiff_t>(before), r.output.end(),
                            '\n');
    }
    r.tail_bytes = reader.size() - reader.offset();

    std::string before = read_all(stem(rec) + ".out");
    before.resize(before.rfind('\n') + 1); // 被杀时可能只写了半行，那半行不算
    const bool finished = before.ends_with(kEnd);
    if (finished)
        before.resize(before.size() - std::strlen(kEnd));
    std::istringstream then(before), now(r.output);
    for (std::ptrdiff_t n = 1;; ++n) {
        std::string a, b;
        const bool have_a = static_cast<bool>(std::getline(then, a));
        const bool have_b = static_cast<bool>(std::getline(now, b));
        if (!have_a && !have_b)
            break;
        if (!have_a && !finished && n > written) {
            ++r.missing_lines;
        } else if (!have_a || a != b) {
            r.first_diff = "第 " + std::to_string(n) + " 行。当时：" + (have_a ? a : "没有") +
                           "。重放：" + (have_b ? b : "没有");
            break;
        }
    }
    return r;
}

} // namespace quant::trader

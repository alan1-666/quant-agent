#pragma once

// 核心线程里确定性的那一半：消息进来，写日志，交给 Desk，命令出去。
// 不看时钟、不起线程、不碰网络，所以拿日志能原样重放（架构文档 §5.1）。
//
// 一次启动写三个文件，名字都以启动时刻（UTC 纳秒）开头：
//   core-<启动时刻>.rec             输入。按实际消费的先后，先写后处理
//   core-<启动时刻>.accounts.jsonl  重放还需要的东西：第一行是启动时的熔断和配置的哈希，
//                                   之后每加一个账户一行。它对应输入里第几条「策略加载了」，按顺序就能对上
//   core-<启动时刻>.out             输出。每条命令、每个熔断事件一行文字。正常退出时最后一行是 end

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common.hpp"
#include "config.hpp"
#include "quant/core/recfile.hpp"
#include "quant/oms/runtime.hpp"
#include "state.hpp"

namespace quant::trader {

class CoreEngine {
public:
    CoreEngine(const Config& config, const SavedState& saved, std::int64_t boot_ns);

    // spec 只跟着「策略加载了」来，说明要新建账户。处理完，命令和事件在 commands()、events() 里，
    // 下一次 on 之前有效。
    void on(const core::Msg& msg, const AccountSpec* spec);
    const std::vector<core::GatewayCmd>& commands() const { return commands_; }
    const std::vector<risk::CircuitEvent>& events() const { return events_; }
    // 这一条产生的输出写成文字，接在 out 后面。
    void output(std::string& out) const;
    oms::Desk& desk() { return desk_; }

private:
    const Config& config_;
    oms::Desk desk_;
    std::vector<core::GatewayCmd> commands_;
    std::vector<risk::CircuitEvent> events_;
};

// 只追加的文本文件。先攒着，flush 时一次写出去。写不进去抛 std::runtime_error。
class LineWriter {
public:
    explicit LineWriter(const std::string& path);
    ~LineWriter();
    LineWriter(const LineWriter&) = delete;
    LineWriter& operator=(const LineWriter&) = delete;
    void append(const std::string& text) { buffer_ += text; }
    std::string& buffer() { return buffer_; } // 直接往里写，省一次拼接
    void flush();

private:
    std::string path_, buffer_;
    int fd_;
};

// 上面三个文件的写入方。
class CoreLog {
public:
    CoreLog(const std::string& dir, std::int64_t boot_ns, const std::string& build,
            const Config& config, const SavedState& saved);
    void input(const core::Msg& msg) { input_.write(msg); }
    void account(const AccountSpec& spec); // 马上写盘
    void output(const CoreEngine& engine) { engine.output(output_.buffer()); }
    void flush();
    void finish(); // 正常退出时：写上结束标记，断电也不丢

private:
    core::RecWriter input_;
    LineWriter accounts_, output_;
};

struct ReplayResult {
    std::uint64_t messages = 0, commands = 0;
    std::string output;                    // 重放出来的全部输出
    std::optional<std::string> first_diff; // 和当时的输出第一处不同，写明第几行、两边各是什么
    // 进程被杀时，最后几行输出可能没来得及写，不算不同，这里记少了几行。每个 Tick
    // 处理完都会写一次盘， 所以最多少掉最后一个 Tick
    // 之后的。比这更多，或者是正常退出的，少一行也算不一致。
    std::uint64_t missing_lines = 0;
    std::uint64_t tail_bytes = 0; // 输入日志末尾写了一半的字节
};
// rec 是输入日志的路径，另外两个文件在旁边。
// 构建、配置、refdata 和当时的不一样，或者文件损坏，抛 std::runtime_error。
ReplayResult replay_core(const Config& config, const std::string& rec, const std::string& build);

} // namespace quant::trader

#pragma once

// 加载并运行一个策略模块（wasm）。模块是不可信的：可能是 LLM 写的，也可能被改过。
//
// 这里守住的边界：
//   加载时   导入表必须为空；四个导出函数和内存必须齐全；约定版本必须一致；策略声明必须合理。
//   每次调用 指令数有上限（死循环会被掐掉）；内存有上限；模块返回的每个地址都核对过不越界；
//            需要的话再限占用的时间（Limits::wall_ms）；
//            输出的品种必须在声明里、仓位必须是 [-1, 1] 内的有限数；
//            当前生效的所有品种目标，绝对值加起来不能超过 1。
// 任何一条不满足都抛异常，不做修正。on_bar 抛过一次之后这个对象就不能再用。

#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

#include "quant/wasm/abi.hpp"

namespace quant::wasm {

class InputLogWriter;

// 模块不符合约定，拒绝加载。
struct LoadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 运行时出错：模块 trap（panic、越界、指令数用完、占用太久），或者输出不合法。
struct StrategyError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 只编译，编完就扔。不是合法的 wasm 抛 LoadError。
// 编译没有耗时和内存的上限，几百 KB 的模块就能编上十几秒、占几个 GB。
// 来路不明的模块，先在一个限了额的进程里用它试一遍（apps/trader/trial_compile.hpp）。
// 编法和 wall_ms 大于 0 时一样，所以这里编得过，那边也编得过，时间也差不多。
void check_compiles(std::span<const std::uint8_t> wasm);

struct Limits {
    // 每次调用最多执行的指令数（wasmtime 的 fuel，大致一条指令一个单位）。
    std::uint64_t fuel_per_call = 50'000'000;
    // 线性内存上限，字节。
    std::uint64_t memory_bytes = 64ull << 20;
    // 函数表最多几项。种子策略只有几十项。
    std::int64_t table_elements = 100'000;
    // 声明里最多几个品种。
    std::uint32_t max_instruments = 1024;
    // 装载一次、调用一次 on_bar，各自最多占多少毫秒，超过就打断，按出错算。0：不限。
    // 指令数管不住时间：缓存里没有、要去内存取的读，也只算一条指令，把额度用满能跑好几秒。
    // 它看的是钟，机器一忙，同样的输入可能就不是同样的结果。所以默认不限，回测和重放都不要设。
    std::uint32_t wall_ms = 0;
};

struct Spec {
    std::uint32_t bar_minutes{};
    std::uint32_t warmup_bars{};
    std::vector<std::uint32_t> instruments;
    bool rolling = false; // 成员会变：不要求所有品种同时有数据
};

struct Target {
    std::uint32_t instrument_id{};
    double weight{};
    friend bool operator==(const Target&, const Target&) = default;
};

class StrategyModule {
public:
    // 加载失败抛 LoadError。
    explicit StrategyModule(std::span<const std::uint8_t> wasm, Limits limits = {});
    ~StrategyModule();
    StrategyModule(StrategyModule&&) noexcept;
    StrategyModule& operator=(StrategyModule&&) noexcept;

    const Spec& spec() const;

    // 把这一分钟刚收盘的 1 分钟线交给策略，返回新的目标仓位；空表示沿用上一次的。
    // 返回的内容在下一次调用前有效。出错抛 StrategyError。
    // 某个品种这一分钟没有数据，就不放进 bars。
    std::span<const Target> on_bar(std::int64_t now_ns, std::span<const layout::BarInput> bars,
                                   bool warmup = false);

    // 从现在起，每次调用模块之前先把输入写进这份日志（input_log.hpp）。空指针表示不记。
    // 在调用之前写，所以策略把整个进程拖死时，日志里也有害死它的那一条。
    // 写日志失败时 on_bar 抛 std::runtime_error（不是 StrategyError），这一次没有喂给模块。
    void set_input_log(InputLogWriter* log);

    // 上一次 on_bar 写给模块的原始字节。
    std::span<const std::uint8_t> last_input() const;

    // 上一次调用用掉的指令数。
    std::uint64_t last_fuel_used() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quant::wasm

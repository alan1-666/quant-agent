#include "quant/wasm/strategy_module.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <wasmtime.hh>

#include "quant/wasm/abi.hpp"
#include "quant/wasm/input_log.hpp"

namespace quant::wasm {
namespace {

constexpr std::size_t kPanicTextMax = 1024;
constexpr std::chrono::milliseconds kTick{50}; // 限时的模块多久看一次钟，也是最多晚多少才打断

// 带类型的调用：签名只在加载时核对一次，参数和返回值走栈上的数组，不分配内存。
using Fn1 = wasmtime::TypedFunc<std::uint32_t, std::uint32_t>;

// timed：编出来的代码在每个函数开头、每次循环回头时都看一眼引擎的计数器，到了数就中断。
wasmtime::Engine make_engine(bool timed) {
    wasmtime::Config config;
    config.consume_fuel(true);
    config.epoch_interruption(timed);
    // NaN 的位模式在不同 CPU 上可能不同，统一成一种，保证跨平台结果一致。
    config.cranelift_nan_canonicalization(true);
    // 策略不需要线程；relaxed-simd 的结果依赖 CPU，关掉。
    // 编译在调用线程上做，不起线程池：交易进程里不要有我们不知道的线程。
    // （预编译库没有经过 tsan 插桩，它的线程池在 Linux 的 tsan 下还会被误报成数据竞争。）
    config.parallel_compilation(false);
    config.wasm_threads(false);
    config.wasm_relaxed_simd(false);
    return wasmtime::Engine(std::move(config));
}

// 限时的模块共用这一个引擎：计数器是引擎的，要有个线程按时给它加一，共用就只要一个线程。
// 它除了睡觉和加一什么都不碰，手里拿着引擎自己的一份引用，进程退出时不用等它。
const wasmtime::Engine& timed_engine() {
    static const wasmtime::Engine engine = [] {
        wasmtime::Engine e = make_engine(true);
        std::thread([e] {
            for (;;) {
                std::this_thread::sleep_for(kTick);
                e.increment_epoch();
            }
        }).detach();
        return e;
    }();
    return engine;
}

wasmtime::Module compile(wasmtime::Engine& engine, std::span<const std::uint8_t> wasm) {
    std::vector<std::uint8_t> bytes(wasm.begin(), wasm.end());
    auto compiled = wasmtime::Module::compile(engine, bytes);
    if (!compiled)
        throw LoadError("不是合法的 wasm 模块：" + compiled.err().message());
    return compiled.ok();
}

} // namespace

void check_compiles(std::span<const std::uint8_t> wasm) {
    wasmtime::Engine engine = make_engine(true);
    compile(engine, wasm);
}

struct StrategyModule::Impl {
    Limits limits;
    wasmtime::Engine engine;
    wasmtime::Store store;
    std::optional<wasmtime::Memory> memory;
    std::optional<Fn1> fn_input;
    std::optional<Fn1> fn_on_bar;
    // qs_input 上一次给的缓冲区。够大就接着用，不再每根线问一遍地址。
    std::uint32_t in_addr = 0;
    std::uint32_t in_capacity = 0;
    std::uint32_t panic_addr = UINT32_MAX; // 还没问到地址：落在内存外面，panic_text 就是空
    Spec spec;
    std::vector<std::uint8_t> input;
    std::vector<Target> targets;
    std::vector<double> standing; // 每个声明的品种当前生效的目标的绝对值
    std::uint64_t fuel_used = 0;
    bool dead = false;
    InputLogWriter* log = nullptr;

    explicit Impl(Limits l)
        : limits(l), engine(l.wall_ms > 0 ? timed_engine() : make_engine(false)), store(engine) {
        // 表也占宿主的内存，一项 8 字节，不限的话模块每次调用都能再长几百 MB
        store.limiter(static_cast<std::int64_t>(limits.memory_bytes), limits.table_elements, 1, -1,
                      1);
    }

    std::span<std::uint8_t> mem() {
        auto data = memory->data(store);
        return {data.data(), data.size()};
    }

    // 模块给的地址一律先核对：[addr, addr + size) 必须落在线性内存里。
    template <class Error>
    std::span<std::uint8_t> region(std::uint32_t addr, std::uint64_t size, const char* what) {
        auto m = mem();
        if (addr > m.size() || size > m.size() - addr)
            throw Error(std::string(what) + " 的地址越界：" + std::to_string(addr) + " + " +
                        std::to_string(size) + "，内存只有 " + std::to_string(m.size()) + " 字节");
        return m.subspan(addr, size);
    }

    template <class T, class Error> T read(std::uint32_t addr, const char* what) {
        T value;
        std::memcpy(&value, region<Error>(addr, sizeof(T), what).data(), sizeof(T));
        return value;
    }

    // trap 之后直接读 panic 缓冲区。读不到就返回空，原因仍然有 wasmtime 自己的信息。
    std::string panic_text() {
        auto m = mem();
        if (panic_addr > m.size() || m.size() - panic_addr < 4)
            return {};
        std::uint32_t len;
        std::memcpy(&len, m.data() + panic_addr, 4);
        if (len == 0 || len > kPanicTextMax || m.size() - panic_addr - 4 < len)
            return {};
        // 到第一个 0 为止：这段文字是模块写的，夹一个 0 就能把后面真正的原因从 what() 里截掉
        return std::string(reinterpret_cast<const char*>(m.data()) + panic_addr + 4, len).c_str();
    }

    // 从现在起最多再跑 wall_ms。多给一格：现在这一格已经过去了一部分。
    void start_clock() {
        if (limits.wall_ms > 0)
            store.context().set_epoch_deadline(
                (limits.wall_ms + kTick.count() - 1) / kTick.count() + 1);
    }

    std::string reason(const wasmtime::TrapError& e) const {
        const auto* trap = std::get_if<wasmtime::Trap>(&e.data);
        const bool late = trap && trap->code() == WASMTIME_TRAP_CODE_INTERRUPT;
        return (late ? "跑得太久，一次最多 " + std::to_string(limits.wall_ms) + " 毫秒\n" : "") +
               e.message();
    }

    // 调一个返回 u32 的导出函数。每次调用前把指令数额度加满。
    template <class Error, class Params>
    std::uint32_t call(const wasmtime::TypedFunc<Params, std::uint32_t>& fn, const Params& params,
                       const char* name) {
        store.context().set_fuel(limits.fuel_per_call).unwrap();
        auto result = fn.call(store, params);
        fuel_used = limits.fuel_per_call - store.context().get_fuel().unwrap();
        if (!result) {
            std::string why = reason(result.err());
            if (auto text = panic_text(); !text.empty())
                why = text + "\n" + why;
            throw Error(std::string(name) + " 出错：" + why);
        }
        return result.ok();
    }
};

StrategyModule::StrategyModule(std::span<const std::uint8_t> wasm, Limits limits)
    : impl_(std::make_unique<Impl>(limits)) {
    auto& s = *impl_;
    auto module = compile(s.engine, wasm);

    for (const auto& import : module.imports())
        throw LoadError("模块不允许有导入，但它导入了 " + std::string(import.module()) + "." +
                        std::string(import.name()));

    // 下面几个函数都是模块的代码：实例化时的 start、qs_panic_buf、qs_spec。时间合在一起算
    s.start_clock();
    s.store.context().set_fuel(limits.fuel_per_call).unwrap();
    auto created = wasmtime::Instance::create(s.store, module, {});
    if (!created)
        throw LoadError("实例化失败：" + s.reason(created.err()));
    auto instance = created.ok();

    // 导出的函数必须存在，而且签名是「n 个 i32 → 一个 i32」。
    auto func = [&]<class Params>(std::type_identity<Params>, std::string_view name) {
        auto ext = instance.get(s.store, name);
        auto* fn = ext ? std::get_if<wasmtime::Func>(&*ext) : nullptr;
        if (!fn)
            throw LoadError("模块缺少导出函数 " + std::string(name));
        auto typed = fn->typed<Params, std::uint32_t>(s.store);
        if (!typed)
            throw LoadError("导出函数 " + std::string(name) + " 的签名不对");
        return typed.ok();
    };
    constexpr std::type_identity<std::tuple<>> no_params;
    constexpr std::type_identity<std::uint32_t> one_param;
    auto fn_spec = func(no_params, "qs_spec");
    auto fn_panic = func(no_params, "qs_panic_buf");
    s.fn_input = func(one_param, "qs_input");
    s.fn_on_bar = func(one_param, "qs_on_bar");

    auto mem = instance.get(s.store, "memory");
    auto* memory = mem ? std::get_if<wasmtime::Memory>(&*mem) : nullptr;
    if (!memory)
        throw LoadError("模块没有导出内存 memory");
    s.memory = *memory;

    s.panic_addr = s.call<LoadError>(fn_panic, {}, "qs_panic_buf");
    auto spec_addr = s.call<LoadError>(fn_spec, {}, "qs_spec");
    auto header = s.read<layout::SpecHeader, LoadError>(spec_addr, "策略声明");
    if (header.abi_version != layout::kAbiVersion)
        throw LoadError("约定版本不一致：模块是 " + std::to_string(header.abi_version) +
                        "，宿主是 " + std::to_string(layout::kAbiVersion));
    if (header.bar_minutes == 0 || header.warmup_bars == 0)
        throw LoadError("策略声明里 bar_minutes 和 warmup_bars 都必须大于 0");
    if (header.n_instruments == 0 || header.n_instruments > limits.max_instruments)
        throw LoadError("策略声明的品种数不合理：" + std::to_string(header.n_instruments));
    auto ids = s.region<LoadError>(spec_addr + sizeof(layout::SpecHeader),
                                   4ull * header.n_instruments, "品种列表");
    s.spec.bar_minutes = header.bar_minutes;
    s.spec.warmup_bars = header.warmup_bars;
    s.spec.rolling = (header.flags & layout::kFlagRolling) != 0;
    s.spec.instruments.resize(header.n_instruments);
    s.standing.resize(header.n_instruments);
    std::memcpy(s.spec.instruments.data(), ids.data(), ids.size());
    auto sorted = s.spec.instruments;
    std::sort(sorted.begin(), sorted.end());
    if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
        throw LoadError("策略声明里有重复的品种");
}

StrategyModule::~StrategyModule() = default;
StrategyModule::StrategyModule(StrategyModule&&) noexcept = default;
StrategyModule& StrategyModule::operator=(StrategyModule&&) noexcept = default;

const Spec& StrategyModule::spec() const {
    return impl_->spec;
}
void StrategyModule::set_input_log(InputLogWriter* log) {
    impl_->log = log;
}
std::span<const std::uint8_t> StrategyModule::last_input() const {
    return impl_->input;
}
std::uint64_t StrategyModule::last_fuel_used() const {
    return impl_->fuel_used;
}

std::span<const Target>
StrategyModule::on_bar(std::int64_t now_ns, std::span<const layout::BarInput> bars, bool warmup) {
    auto& s = *impl_;
    if (s.dead)
        throw StrategyError("这个策略已经出过错，不能再调用");

    layout::InputHeader header{now_ns, static_cast<std::uint32_t>(bars.size()),
                               warmup ? layout::kFlagWarmup : 0};
    s.input.resize(sizeof(header) + bars.size_bytes());
    std::memcpy(s.input.data(), &header, sizeof(header));
    if (!bars.empty())
        std::memcpy(s.input.data() + sizeof(header), bars.data(), bars.size_bytes());

    if (s.log)
        s.log->append(s.input);

    s.dead = true; // 从这里到正常返回前都算出错；中途抛异常就一直是 true
    s.start_clock();
    auto len = static_cast<std::uint32_t>(s.input.size());
    if (len > s.in_capacity) {
        s.in_addr = s.call<StrategyError>(*s.fn_input, len, "qs_input");
        s.in_capacity = len;
    }
    // 地址来自模块，每次写之前仍然核对。
    auto in = s.region<StrategyError>(s.in_addr, len, "输入缓冲区");
    std::memcpy(in.data(), s.input.data(), len);

    auto out_addr = s.call<StrategyError>(*s.fn_on_bar, len, "qs_on_bar");
    auto out = s.read<layout::OutputHeader, StrategyError>(out_addr, "输出");
    if (out.n_targets > s.spec.instruments.size())
        throw StrategyError("输出的目标数 " + std::to_string(out.n_targets) +
                            " 超过了声明的品种数");
    auto raw =
        s.region<StrategyError>(out_addr + sizeof(layout::OutputHeader),
                                sizeof(layout::Target) * std::uint64_t{out.n_targets}, "输出");
    s.targets.clear();
    for (std::uint32_t i = 0; i < out.n_targets; ++i) {
        layout::Target t;
        std::memcpy(&t, raw.data() + i * sizeof(layout::Target), sizeof(t));
        const auto& ids = s.spec.instruments;
        if (std::find(ids.begin(), ids.end(), t.instrument_id) == ids.end())
            throw StrategyError("输出里的品种 " + std::to_string(t.instrument_id) +
                                " 不在策略声明里");
        if (!std::isfinite(t.weight) || t.weight < -1.0 || t.weight > 1.0)
            throw StrategyError("品种 " + std::to_string(t.instrument_id) +
                                " 的目标仓位不在 [-1, 1] 内：" + std::to_string(t.weight));
        s.targets.push_back({t.instrument_id, t.weight});
        s.standing[static_cast<std::size_t>(std::find(ids.begin(), ids.end(), t.instrument_id) -
                                            ids.begin())] = std::fabs(t.weight);
    }
    // 几个品种共用一份资金。没设的品种沿用上一次的目标，所以要拿当前生效的全部目标来加。
    double gross = std::accumulate(s.standing.begin(), s.standing.end(), 0.0);
    if (gross > 1.0 + 1e-9) // 余量只为浮点误差，例如三个 1/3
        throw StrategyError("所有品种目标仓位的绝对值加起来是 " + std::to_string(gross) +
                            "，超过了 1");
    s.dead = false;
    return s.targets;
}

} // namespace quant::wasm

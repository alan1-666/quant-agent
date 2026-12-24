#pragma once

// 端到端测试的一整个世界：临时目录、品种表、配置、策略目录、可以拨的时钟、假网关、交易进程。
//
// 时钟由测试一步步往前拨。每拨一步，等网关把行情发到这个时刻、各个线程都处理完，再拨下一步。
// 所以一小时的行情几秒就跑完，也不靠睡觉碰运气。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <spawn.h>
#include <unistd.h>
#include <wasmtime.hh>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include "fake_gateway.hpp"
#include "quant/core/recfile.hpp"
#include "quant/wasm/abi.hpp"
#include "quant/wasm/input_log.hpp"
#include "trader.hpp"

extern char** environ;

namespace quant::trader::test {

namespace fs = std::filesystem;
using nlohmann::json;
using namespace quant::core;

inline constexpr std::int64_t kDay = 24 * kHourNs;
inline constexpr std::int64_t kNoon = 1'772'323'200'000'000'000 + 12 * kHourNs; // 2026-03-01 12:00

inline std::string hex(const void* data, std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) {
        constexpr char kDigits[] = "0123456789abcdef";
        const auto b = static_cast<const unsigned char*>(data)[i];
        out += {kDigits[b >> 4], kDigits[b & 15]};
    }
    return out;
}

inline std::vector<std::uint8_t> bytes_of(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in)
        throw std::runtime_error("打不开 " + p.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

// 一次写出全部内容，和真的同步程序一样不会被读到一半。
inline void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    write_atomically(p.string(), text);
}

// 1 分钟线、不用预热、每分钟都给同一个目标的策略。
//   weight     目标
//   trap_from  收盘时刻（分钟数）到了这个就崩，0 表示不崩
inline std::vector<std::uint8_t> constant_strategy(double weight, std::uint32_t instrument = 1,
                                                   std::int64_t trap_from = 0) {
    char wat[4096];
    std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\%02x\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\%02x\00\00\00\00\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32)
            (if (i32.and (i64.ne (i64.const %lld) (i64.const 0))
                         (i64.ge_s (i64.load (i32.const 128)) (i64.const %lld)))
                (then unreachable))
            (f64.store (i32.const 528) (f64.const %.17g))
            i32.const 512)))",
                  instrument, instrument, static_cast<long long>(trap_from),
                  static_cast<long long>(trap_from), weight);
    return wasmtime::wat2wasm(wat).unwrap();
}

// 出错时留下的说明不是合法 UTF-8 的模块。at_load：一加载就崩；不然第一次调用才崩。
inline std::vector<std::uint8_t> garbled_strategy(bool at_load) {
    const std::string text = "i32.const 0", trap = "unreachable";
    return wasmtime::wat2wasm(R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 64) "\02\00\00\00\ff\fe")
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32) unreachable)
        (func (export "qs_spec") (result i32) )" +
                              (at_load ? trap : text) + "))")
        .unwrap();
}

// 合法、三百多 KB，但编译要十秒上下、好几个 GB 的模块：一个大函数，几千个局部变量，两万个分支。
inline std::vector<std::uint8_t> slow_to_compile_strategy(unsigned seed) {
    constexpr unsigned kLocals = 2000;
    std::mt19937 rng(seed);
    auto local = [&] { return " " + std::to_string(1 + static_cast<unsigned>(rng()) % kLocals); };
    std::string wat = R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32) (local)";
    for (unsigned i = 0; i < kLocals; ++i)
        wat += " i64";
    wat += ")";
    for (int i = 0; i < 20'000; ++i)
        wat += "(if (i32.wrap_i64 (local.get" + local() + ")) (then (local.set" + local() +
               " (i64.add (local.get" + local() + ") (local.get" + local() + ")))))";
    return wasmtime::wat2wasm(wat + " i32.const 512))").unwrap();
}

// 1 分钟线。双数分钟给 weight，单数分钟给 -weight：每分钟都要换仓。
inline std::vector<std::uint8_t> flip_strategy(double weight) {
    char wat[4096];
    std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32)
            (f64.store (i32.const 528)
                (select (f64.const %.17g) (f64.const %.17g)
                        (i64.eqz (i64.and (i64.const 1)
                            (i64.div_s (i64.load (i32.const 128)) (i64.const 60000000000))))))
            i32.const 512)))",
                  weight, -weight);
    return wasmtime::wat2wasm(wat).unwrap();
}

// 1 分钟线，目标不变，但每次调用先空转两百万圈，用掉大半的指令数额度。
inline std::vector<std::uint8_t> slow_to_run_strategy(double weight) {
    char wat[4096];
    std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32) (local $i i32)
            (loop $again
                (f64.store (i32.const 1024)
                    (f64.sqrt (f64.add (f64.load (i32.const 1024)) (f64.const 1))))
                (br_if $again (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1)))
                                        (i32.const 2000000))))
            (f64.store (i32.const 528) (f64.const %.17g))
            i32.const 512)))",
                  weight);
    return wasmtime::wat2wasm(wat).unwrap();
}

// 每条指令都要等内存的模块：在 32 MB 里照着一条打乱的链一步步读，下一个地址要等这次读出来才知道，
// 缓存和预取都帮不上忙。读一次只算一条指令，所以指令数额度还没用完，就能拖上好几秒。
//   at_load   加载时跑的三处（start、qs_panic_buf、qs_spec）各读多少千次
//   per_call  调用时跑的两处（第一次才有的 qs_input、每次的 qs_on_bar）各读多少千次
// 最多 45,000 左右，再多就先用完指令数了；start 还要建那条链，只能到 35,000。
inline std::vector<std::uint8_t> slow_memory_strategy(int at_load, int per_call) {
    std::string chain = "(local.get $p)";
    for (int i = 0; i < 1000; ++i)
        chain = "(i32.load " + chain + ")";
    auto crawl = [](int n) { return "(call $crawl (i32.const " + std::to_string(n) + "))"; };
    return wasmtime::wat2wasm(R"((module (memory (export "memory") 1024)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00")
        (func $crawl (param $n i32) (local $p i32)
            (if (i32.eqz (local.get $n)) (then (return)))
            (local.set $p (i32.const 33554432))
            (loop $again
                (local.set $p )" +
                              chain + R"()
                (br_if $again (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
            (i32.store (i32.const 1024) (local.get $p)))
        (func $start (local $i i32) ;; 64 字节一个格子，每格记着下一格在哪
            (loop $again
                (i32.store (i32.add (i32.const 33554432) (i32.shl (local.get $i) (i32.const 6)))
                    (i32.add (i32.const 33554432) (i32.shl (i32.and (i32.const 524287)
                        (i32.add (i32.mul (local.get $i) (i32.const 1664525))
                                 (i32.const 1013904223))) (i32.const 6))))
                (br_if $again (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1)))
                                        (i32.const 524288))))
            )" + crawl(at_load) +
                              R"()
        (start $start)
        (func (export "qs_spec") (result i32) )" +
                              crawl(at_load) + R"( i32.const 0)
        (func (export "qs_input") (param i32) (result i32) )" +
                              crawl(per_call) + R"( i32.const 128)
        (func (export "qs_panic_buf") (result i32) )" +
                              crawl(at_load) + R"( i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32) )" +
                              crawl(per_call) + R"( i32.const 512)))")
        .unwrap();
}

// 1 分钟线。exit_at 收盘之前每分钟都给 weight，那一根给 0，之后不再开口：只在变化时才输出的策略。
inline std::vector<std::uint8_t> exit_once_strategy(double weight, std::int64_t exit_at) {
    char wat[4096];
    std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 520) "\01\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32)
            (i32.store (i32.const 512) (i64.le_s (i64.load (i32.const 128)) (i64.const %lld)))
            (f64.store (i32.const 528)
                (select (f64.const %.17g) (f64.const 0)
                        (i64.lt_s (i64.load (i32.const 128)) (i64.const %lld))))
            i32.const 512)))",
                  static_cast<long long>(exit_at), weight, static_cast<long long>(exit_at));
    return wasmtime::wat2wasm(wat).unwrap();
}

// 1 分钟线，目标是品种 1 最近一次结算的资金费率乘上 scale。
inline std::vector<std::uint8_t> funding_strategy(double scale) {
    char wat[4096];
    std::snprintf(wat, sizeof wat, R"((module (memory (export "memory") 1)
        (data (i32.const 0) "\02\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\01\00\00\00")
        (data (i32.const 512) "\01\00\00\00\00\00\00\00\01\00\00\00\00\00\00\00")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 128)
        (func (export "qs_panic_buf") (result i32) i32.const 64)
        (func (export "qs_on_bar") (param i32) (result i32)
            (f64.store (i32.const 528)
                (f64.mul (f64.load (i32.const %zu)) (f64.const %.17g)))
            i32.const 512)))",
                  128 + sizeof(wasm::layout::InputHeader) +
                      offsetof(wasm::layout::BarInput, funding_rate),
                  scale);
    return wasmtime::wat2wasm(wat).unwrap();
}

// 1 分钟线，品种 1 到 n，每分钟给每个品种同一个目标，不管这一分钟谁有线。
// declared 比 n 大：成员会变，n 之后的每次都给 0。先把名单全部归零、再给入选的设仓位，是很自然的
// 写法，SDK 也允许。
inline std::vector<std::uint8_t> basket_strategy(std::uint32_t n, double weight,
                                                 std::uint32_t declared = 0,
                                                 const std::string& on_bar = "i32.const 1024") {
    declared = std::max(declared, n);
    auto escaped = [](const auto&... parts) { // WAT 里的字节串
        std::string out;
        auto add = [&](const auto& v) {
            const std::string digits = hex(&v, sizeof v);
            for (std::size_t i = 0; i < digits.size(); i += 2)
                out += "\\" + digits.substr(i, 2);
        };
        (add(parts), ...);
        return out;
    };
    std::string spec = escaped(wasm::layout::SpecHeader{wasm::layout::kAbiVersion, 1, 1, declared,
                                                        declared > n ? 1u : 0u});
    std::string output = escaped(wasm::layout::OutputHeader{declared, 0});
    for (std::uint32_t id = 1; id <= declared; ++id) {
        spec += escaped(id);
        output += escaped(wasm::layout::Target{id, 0, id > n ? 0.0 : weight});
    }
    return wasmtime::wat2wasm("(module (memory (export \"memory\") 1) (data (i32.const 0) \"" +
                              spec + "\") (data (i32.const 1024) \"" + output + R"(")
        (func (export "qs_spec") (result i32) i32.const 0)
        (func (export "qs_input") (param i32) (result i32) i32.const 4096)
        (func (export "qs_panic_buf") (result i32) i32.const 2048)
        (func (export "qs_on_bar") (param i32) (result i32) )" +
                              on_bar + "))")
        .unwrap();
}
// 1 分钟线，成员会变，品种 1 到 declared：这一分钟有线的平分 gross，别的给 0。多一个少一个品种，
// 每个的目标都不一样，选币的范围对不对一眼看得出来。
inline std::vector<std::uint8_t> share_strategy(std::uint32_t declared, double gross) {
    char body[1024];
    std::snprintf(body, sizeof body, R"((local $i i32)
        (loop $clear
            (f64.store (i32.add (i32.const 1040) (i32.shl (local.get $i) (i32.const 4))) (f64.const 0))
            (br_if $clear (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1)))
                                    (i32.const %u))))
        (local.set $i (i32.const 0))
        (loop $share ;; 第 i 根线：品种号在 4096 + 16 + 72 × i，它的目标在 1040 + 16 ×（品种号 − 1）
            (f64.store
                (i32.add (i32.const 1024) (i32.shl
                    (i32.load (i32.add (i32.const 4112) (i32.mul (local.get $i) (i32.const 72))))
                    (i32.const 4)))
                (f64.div (f64.const %.17g) (f64.convert_i32_u (i32.load (i32.const 4104)))))
            (br_if $share (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1)))
                                    (i32.load (i32.const 4104)))))
        i32.const 1024)",
                  declared, gross);
    return basket_strategy(0, 0, declared, body);
}
inline std::vector<std::uint8_t> pair_strategy() {
    return basket_strategy(2, 0.25);
}

// 现场生成的钥匙，不进仓库。
struct SigningKey {
    std::shared_ptr<EVP_PKEY> key;
    // 文件在就接着用：重启前后的配置（里面有公钥）要一样。
    explicit SigningKey(const fs::path& file) {
        std::unique_ptr<BIO, decltype(&BIO_free)> io(BIO_new_file(file.c_str(), "r"), &BIO_free);
        if (io) {
            key.reset(PEM_read_bio_PrivateKey(io.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
            return;
        }
        key.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free);
        io.reset(BIO_new_file(file.c_str(), "w"));
        EXPECT_EQ(
            PEM_write_bio_PrivateKey(io.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr),
            1);
    }
    std::string raw() const {
        unsigned char pub[32];
        std::size_t n = sizeof pub;
        EXPECT_EQ(EVP_PKEY_get_raw_public_key(key.get(), pub, &n), 1);
        return {reinterpret_cast<const char*>(pub), n};
    }
    std::string public_hex() const { return hex(raw().data(), 32); }
    std::string id() const {
        const std::string r = raw();
        const auto d = wasm::sha256({reinterpret_cast<const std::uint8_t*>(r.data()), r.size()});
        return hex(d.data(), 8);
    }
    std::string sign(const std::string& text) const {
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                                    &EVP_MD_CTX_free);
        unsigned char sig[64];
        std::size_t n = sizeof sig;
        EXPECT_EQ(EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()), 1);
        EXPECT_EQ(EVP_DigestSign(ctx.get(), sig, &n,
                                 reinterpret_cast<const unsigned char*>(text.data()), text.size()),
                  1);
        return hex(sig, n);
    }
};

struct World {
    fs::path root;
    bool keep = false;
    std::shared_ptr<std::atomic<std::int64_t>> now;
    json config;
    std::optional<SigningKey> key;
    std::unique_ptr<Trader> trader;
    std::vector<FakeGateway*> fakes; // 每个场所一个，trader 活着的时候有效
    FakeGateway* fake = nullptr;     // 第一个
    std::function<void(FakeGateway&)> before_start;
    // 在假网关外面再包一层
    std::function<std::unique_ptr<venues::Gateway>(std::unique_ptr<FakeGateway>)> wrap;
    std::int64_t step_ns = 5 * kSecondNs;
    std::string program = QUANT_TRADER;   // 试编模块时拉起的程序
    std::int64_t issued_ago_ns = kHourNs; // 实盘签名是多久以前签的

    explicit World(std::int64_t start = kNoon, fs::path where = {})
        : now(std::make_shared<std::atomic<std::int64_t>>(start)) {
        if (where.empty()) {
            const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
            root = fs::temp_directory_path() /
                   ("quant_trader_" + std::to_string(::getpid()) + "_" + info->name());
            fs::remove_all(root);
        } else {
            root = where;
            keep = true;
        }
        for (const char* d : {"strategies/strategies.d", "strategies/demotions"})
            fs::create_directories(root / d);
        key.emplace(root / "key.pem");
        json instruments = json::array();
        for (int id : {1, 2})
            instruments.push_back({{"id", id},
                                   {"venue", "binance_um"},
                                   {"kind", "perp"},
                                   {"symbol", id == 1 ? "BTCUSDT" : "ETHUSDT"},
                                   {"price_exp", 2},
                                   {"qty_exp", 3},
                                   {"tick", "0.10"},
                                   {"lot", "0.001"},
                                   {"min_notional", "50"},
                                   {"maker_fee", "0.0002"},
                                   {"taker_fee", "0.0005"},
                                   {"slippage", "0.0002"}});
        put(root / "refdata.json", json{{"instruments", instruments}}.dump());
        config = {
            {"refdata", root / "refdata.json"},
            {"strategies_dir", root / "strategies"},
            {"state_dir", root / "state"},
            {"record_dir", root / "record"},
            {"results_dir", root / "results"},
            {"public_keys", {key->public_hex()}},
            {"admin_port", 0},
            {"history_minutes", 60},
            {"tick_ms", 500},
            {"min_free_gb", 0},
            {"venues", {{{"name", "binance_um"}, {"gateway", "fake"}, {"instruments", {1, 2}}}}},
            {"accounts", json::array()}};
        for (int id : {101, 102})
            config["accounts"].push_back(
                {{"account_id", id}, {"venue", "binance_um"}, {"mode", "paper"}});
    }
    ~World() {
        trader.reset();
        if (!keep)
            fs::remove_all(root);
    }

    Config load() const {
        put(root / "trader.json", config.dump(2));
        Config c = load_config((root / "trader.json").string());
        c.program = program;
        return c;
    }
    Clock clock() const {
        return [now = now] { return now->load(); };
    }

    // 把 config 里的第 k 个账户改成实盘，接假网关：它收了单从不成交
    void go_live(std::size_t k = 0) {
        config["accounts"][k] = {{"account_id", config["accounts"][k]["account_id"]},
                                 {"venue", "binance_um"},
                                 {"mode", "live"},
                                 {"gateway", json::object()}};
    }

    void strategy(std::uint32_t id, std::uint32_t account, const std::vector<std::uint8_t>& wasm,
                  std::vector<std::uint32_t> instruments = {1}, bool live = false,
                  std::int64_t expires = 0) {
        const auto digest = wasm::sha256(wasm);
        const Money capital = 10'000 * kMoneyOne;
        const fs::path tmp = root / "strategies/strategies.d" / (".tmp-" + std::to_string(id));
        const fs::path dir = root / "strategies/strategies.d" / std::to_string(id);
        fs::remove_all(tmp);
        put(tmp / "strategy.wasm", {wasm.begin(), wasm.end()});
        put(tmp / "manifest.json", json{{"candidate_id", id},
                                        {"strategy_id", id},
                                        {"sha256", hex(digest.data(), 32)},
                                        {"stage", live ? "LIVE_SMALL" : "PAPER"},
                                        {"account_id", account},
                                        {"mode", live ? "live" : "paper"},
                                        {"capital", capital},
                                        {"leverage_bp", 10'000},
                                        {"instruments", instruments}}
                                       .dump());
        if (live) {
            const std::string text = json{
                {"purpose", "quant-strategy-approval"},
                {"version", 1},
                {"sha256", hex(digest.data(), 32)},
                {"stage", "LIVE_SMALL"},
                {"strategy_id", id},
                {"account_id", account},
                {"max_capital", capital},
                {"max_leverage_bp", 10'000},
                {"issued_at_ns", now->load() - issued_ago_ns},
                {"expires_at_ns",
                 expires}}.dump();
            put(tmp / "approval.json",
                json{{"payload", text}, {"signature", key->sign(text)}, {"key_id", key->id()}}
                    .dump());
        }
        fs::remove_all(dir);
        fs::rename(tmp, dir);
    }
    void remove_strategy(std::uint32_t id) const {
        fs::remove_all(root / "strategies/strategies.d" / std::to_string(id));
    }

    void start() {
        fakes.clear();
        trader = std::make_unique<Trader>(
            load(), clock(),
            [this](const VenueSettings& v, venues::MarketConfig m,
                   const std::vector<LiveAccount>& live,
                   Clock c) -> std::unique_ptr<venues::Gateway> {
                FakeGateway::Options o{.poll_ns = 200'000, .accounts = {}, .clock = std::move(c)};
                for (const auto& a : live)
                    o.accounts.insert(a.account_id);
                auto g = std::make_unique<FakeGateway>(v.venue, std::move(m), std::move(o));
                fakes.push_back(g.get());
                if (before_start)
                    before_start(*g);
                if (wrap)
                    return wrap(std::move(g));
                return g;
            });
        fake = fakes.at(0);
        trader->start();
        settle();
    }
    void stop() {
        trader->stop();
        trader.reset();
        fake = nullptr;
        fakes.clear();
    }

    template <class Pred> static void wait_until(Pred pred, const char* what) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!pred()) {
            if (std::chrono::steady_clock::now() > deadline)
                throw std::runtime_error(std::string("等了 60 秒还没等到：") + what);
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    // 现在这一刻的事都处理完。命令从 core 到网关、回报再回来，一来一回要确认两遍。
    void settle() const {
        const std::int64_t t = now->load();
        for (auto* f : fakes)
            wait_until([&] { return f->polled_at() >= t; }, "网关发完行情");
        for (int i = 0; i < 2; ++i) {
            wait_until([&] { return trader->settled(t); }, "各线程处理完");
            for (auto* f : fakes) {
                auto done = std::make_shared<std::atomic<bool>>(false);
                f->post([done] { *done = true; });
                wait_until([&] { return done->load(); }, "网关处理完命令");
            }
        }
        wait_until([&] { return trader->settled(t); }, "各线程处理完");
    }
    void advance(std::int64_t ns) {
        for (const std::int64_t end = *now + ns; *now < end;) {
            *now = std::min(end, *now + step_ns);
            settle();
        }
    }
    // 以后每试编一次就记一笔。返回到现在为止试编过几次。
    void count_trials() {
        program = (root / "counting-trader").string();
        put(program, "#!/bin/sh\necho x >> '" + (root / "trials").string() + "'\nexec '" +
                         QUANT_TRADER + "' \"$@\"\n");
        fs::permissions(program, fs::perms::owner_all);
        put(root / "trials", "");
    }
    std::ptrdiff_t trials() const {
        return std::ranges::count(read_all((root / "trials").string()), 'x');
    }
    // 往前走，直到条件成立，最多走 limit。
    template <class Pred> bool advance_until(Pred pred, std::int64_t limit = 10 * kMinuteNs) {
        for (const std::int64_t end = *now + limit; *now < end;) {
            if (pred())
                return true;
            advance(step_ns);
        }
        return pred();
    }

    struct Reply {
        unsigned status{};
        std::string body;
    };
    Reply http(const std::string& method, const std::string& target, const std::string& body = {},
               std::vector<std::pair<std::string, std::string>> headers = {}) const {
        namespace beast = boost::beast;
        namespace bh = beast::http;
        boost::asio::io_context io;
        beast::tcp_stream s(io);
        s.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(),
                                                 trader->admin_port()));
        bh::request<bh::string_body> req{bh::string_to_verb(method), target, 11};
        req.set(bh::field::host, "127.0.0.1:" + std::to_string(trader->admin_port()));
        if (method == "POST")
            req.set(bh::field::content_type, "application/json");
        for (const auto& [k, v] : headers)
            req.set(k, v);
        req.body() = body;
        req.prepare_payload();
        bh::write(s, req);
        beast::flat_buffer buffer;
        bh::response<bh::string_body> res;
        bh::read(s, buffer, res);
        return {res.result_int(), res.body()};
    }
    Reply cmd(const std::string& what, const std::string& scope) const {
        return http("POST", "/cmd", json{{"cmd", what}, {"scope", scope}}.dump());
    }
    json state() const { return json::parse(http("GET", "/state").body); }
    json account(std::uint32_t id) const {
        const json all = state();
        for (const auto& a : all["accounts"])
            if (a["account_id"] == id)
                return a;
        return nullptr;
    }
    // 持仓，没有这个账户时是空字符串
    std::string position(std::uint32_t account_id, std::uint32_t instrument = 1) const {
        const json all = state();
        for (const auto& p : all["positions"])
            if (p["account_id"] == account_id && p["instrument_id"] == instrument)
                return p["position"];
        return "";
    }
    bool holds(std::uint32_t account_id) const {
        const std::string p = position(account_id);
        return !p.empty() && std::stod(p) != 0;
    }
    json saved_paper(std::uint32_t account_id) const {
        return json::parse(read_all(
            (root / "state" / ("paper-" + std::to_string(account_id) + ".json")).string()));
    }

    std::vector<json> results(const std::string& type) const {
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(root / "results"))
            files.push_back(e.path());
        std::ranges::sort(files);
        std::vector<json> out;
        for (const auto& f : files) {
            std::ifstream in(f);
            for (std::string line; std::getline(in, line);)
                if (json j = json::parse(line); j["t"] == type)
                    out.push_back(std::move(j));
        }
        return out;
    }
    std::vector<json> events(const std::string& kind) const {
        auto all = results("event");
        std::erase_if(all, [&](const json& e) { return e["kind"] != kind; });
        return all;
    }

    // 策略输入日志里的每一次调用，按先后。
    struct Call {
        wasm::layout::InputHeader head;
        std::vector<wasm::layout::BarInput> bars;
    };
    static std::vector<Call> calls_in(const fs::path& log) {
        std::vector<Call> out;
        wasm::InputLogReader r(log);
        while (r.next()) {
            if (r.is_boot())
                continue;
            Call& c = out.emplace_back();
            std::memcpy(&c.head, r.input().data(), sizeof c.head);
            c.bars.resize(c.head.n_bars);
            std::memcpy(c.bars.data(), r.input().data() + sizeof c.head,
                        c.bars.size() * sizeof c.bars[0]);
        }
        return out;
    }
    // 一个策略的输入日志，按启动的先后。只有一个版本时用。
    std::vector<fs::path> input_logs(std::uint32_t strategy = 3) const {
        std::vector<fs::path> out;
        for (const auto& e : fs::directory_iterator(root / "state/inputs"))
            if (e.path().filename().string().starts_with(std::to_string(strategy) + "-"))
                out.push_back(e.path());
        std::ranges::sort(out);
        return out;
    }
    std::vector<Call> calls(std::uint32_t strategy = 3) const {
        std::vector<Call> out;
        for (const auto& log : input_logs(strategy))
            for (auto& c : calls_in(log))
                out.push_back(std::move(c));
        return out;
    }

    std::vector<std::string> core_logs() const {
        std::vector<std::string> out;
        for (const auto& e : fs::directory_iterator(root / "state"))
            if (const auto name = e.path().filename().string();
                name.starts_with("core-") && name.ends_with(".rec"))
                out.push_back(e.path().string());
        std::ranges::sort(out);
        return out;
    }
    // 每一份核心日志重放出来，都要和当时的输出逐条一致。返回重放出的命令数。
    std::uint64_t check_replays() const {
        std::uint64_t commands = 0;
        for (const auto& log : core_logs()) {
            const ReplayResult r = replay_core(load(), log, build_hash());
            EXPECT_FALSE(r.first_diff) << log << "：" << *r.first_diff;
            EXPECT_GT(r.messages, 0u);
            commands += r.commands;
        }
        return commands;
    }
};

inline std::vector<Msg> read_log(const std::string& path) {
    RecReader r(path);
    std::vector<Msg> out;
    while (auto m = r.next())
        out.push_back(*m);
    return out;
}

// 在另一个进程里跑一条测试。那条测试平时跳过，只有给了 QUANT_TRADER_CHILD_DIR 才干活。
inline pid_t start_child(const std::string& test, const fs::path& dir) {
    ::setenv("QUANT_TRADER_CHILD_DIR", dir.c_str(), 1);
    std::string path = self_path(), filter = "--gtest_filter=" + test;
    char* argv[] = {path.data(), filter.data(), nullptr};
    pid_t pid = 0;
    EXPECT_EQ(::posix_spawn(&pid, path.c_str(), nullptr, nullptr, argv, environ), 0);
    ::unsetenv("QUANT_TRADER_CHILD_DIR");
    return pid;
}

inline fs::path child_dir(const char* name) {
    const fs::path dir = fs::temp_directory_path() /
                         ("quant_trader_" + std::string(name) + "_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    return dir;
}

// /metrics 里某一行的值。没有这一行就是 -1。
inline double metric(const std::string& page, const std::string& name) {
    const auto at = page.find("\n" + name + " ");
    return at == std::string::npos ? -1 : std::stod(page.substr(at + name.size() + 2));
}

} // namespace quant::trader::test

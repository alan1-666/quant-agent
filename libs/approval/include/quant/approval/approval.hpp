#pragma once

// 交易机加载策略前的最后一道核对（架构文档 D15、§1）。
//
// 本地目录由 research/live/pull.py 从登记库同步过来，格式见
// docs/notes/approval.md。登记库在研究机上，
// 研究机按「可能整台被攻破」对待，所以这个目录里的东西一样都不信，只信交易机自己的配置（Policy）：
//   哪些公钥能批准，哪个账户是模拟、哪个是实盘。
//
// 模拟盘只核对 .wasm 的 sha256，并且只能进本机配置成模拟的账户。
// 实盘必须有签名：签的内容和清单、.wasm 一致，没过期，签发时间晚于本机记的最近一次降级。
//
// 这里不取时间，时间由调用方传进来。没有全局状态，可以在任何线程上调；会读写磁盘，不要在热路径上调。

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "quant/core/fixed.hpp"

namespace quant::approval {

// 不能加载。信息说明是哪一条没过。
struct Rejected : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class Mode : std::uint8_t { Paper, Live };
enum class Stage : std::uint8_t { Paper, LiveSmall, Live };

struct Policy {
    std::vector<std::string> public_keys; // 32 字节原始公钥的十六进制，keygen 打印出来的那一串
    std::unordered_map<std::uint32_t, Mode> accounts; // 这台机器上有的账户，和它是模拟还是实盘
};

struct Strategy {
    std::uint64_t candidate_id{};
    std::uint32_t strategy_id{};
    std::uint32_t account_id{};
    Stage stage{};
    core::Money capital{};
    std::int64_t leverage_bp{}; // 万分之一，10000 = 1 倍
    std::vector<std::uint32_t>
        instruments; // 没有签名保护，加载后要和模块自己声明的比，不一致就不跑
    std::string sha256;
    std::int64_t issued_at_ns{};    // 签名是什么时候签的；模拟盘是 0，没有签名
    std::int64_t expires_at_ns{};   // 签名什么时候过期；模拟盘是 0，表示不过期
    std::vector<std::uint8_t> wasm; // 核对过的就是这些字节。直接拿去加载，不要再按路径读一遍
};

// strategies.d 下面的策略目录名，排好序。pull.py 正在写的临时目录（. 开头）不算。
std::vector<std::string> list(const std::filesystem::path& root);

// 读一个策略并核对。name 是 list 给出的目录名。任何一条不满足都抛 Rejected。
Strategy load(const std::filesystem::path& root, std::string_view name, const Policy& policy,
              std::int64_t now_ns);

// 降级记录：root/demotions 下面的空文件，文件名是 <策略号>.<纳秒>。只加不改，pull.py 也往这里记。
// 记不进去抛 std::system_error。
void record_demotion(const std::filesystem::path& root, std::uint32_t strategy_id,
                     std::int64_t ts_ns);

// 最近一次降级的时间，没有就是 0。目录不在、或者里面有看不懂的文件，抛 Rejected：
// 读不准的时候当成「没降过级」，旧签名就能重新用了。
std::int64_t last_demotion(const std::filesystem::path& root, std::uint32_t strategy_id);

} // namespace quant::approval

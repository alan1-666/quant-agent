#pragma once

// 交易进程的配置（样例 config/trader.example.json）。
//
// 不认识的字段、类型不对、范围不对，一律抛 std::invalid_argument：限额写错一个字母就静默用默认值，
// 比启动失败危险得多。金额和比例写成十进制字符串，直接解析成定点数。

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "common.hpp"
#include "quant/approval/approval.hpp"
#include "quant/core/idle.hpp"
#include "quant/core/refdata.hpp"
#include "quant/oms/runtime.hpp"
#include "quant/venues/gateway.hpp"

namespace quant::trader {

struct AccountSettings {
    std::uint32_t account_id{};
    core::Venue venue{};
    approval::Mode mode{};  // 必须明确写 paper 或 live，没有默认值
    nlohmann::json gateway; // 实盘账户交给网关的凭证配置，内容由各家网关定。模拟账户不许有

    oms::Algo algo = oms::Algo::PassiveThenCross;
    std::int64_t rebalance_bp = 50;               // 再平衡阈值，资金的万分之几
    std::int64_t price_band = 5'000'000;          // 限价最多偏离标记价，10^-8
    std::int64_t stale_after_ns = 60 * kSecondNs; // 行情这么久没更新就只许减仓
    int orders_per_window = 50;                   // 10 秒内最多下几张单，策略和场所同一个数
    risk::RealtimeLimits risk;
};

struct VenueSettings {
    core::Venue venue{};
    std::string gateway; // 网关的种类，见 gateway_factory.hpp
    // 这台机器在这个场所交易哪些品种。refdata 里有研究用过的全部品种，已经下架的也在。
    // 整份交给网关的话，死人开关的请求额度不够，进程起不来；还会因为查不到下架的那几个，
    // 不让实盘账户下单。没列出的品种只用来认编号。
    std::vector<std::uint32_t> instruments;
    nlohmann::json options = nlohmann::json::object(); // 原样交给网关
    // 启动时补多长的历史，不写就和全局的一样。各家给得出的不一样：Hyperliquid 只留最近 5000 根
    std::int64_t history_minutes{};
    int cpu = -1;
};

struct Config {
    std::string refdata_path;
    std::vector<core::Instrument> refdata;
    std::string strategies_dir; // research/live/pull.py 写的那个目录
    std::string state_dir;      // 熔断、参照点、模拟账户、输入日志。丢了等于忘掉所有熔断
    std::string record_dir;     // 行情录制
    std::string results_dir;    // 给 research/live/ship.py 灌库的 jsonl
    std::vector<std::string> public_keys;
    std::uint16_t admin_port{}; // 只在 127.0.0.1 上听。0 表示随便挑一个，测试用

    std::int64_t history_minutes = 14 * 1440;  // 留多长的 1 分钟线给策略预热，不够的策略不加载
    std::int64_t bar_wait_ns = 10 * kSecondNs; // 等齐同一分钟的线最多等多久
    std::int64_t tick_ns = 100'000'000;
    std::int64_t min_free_bytes = 10ll << 30; // 磁盘剩余少于这个就停止录制
    bool record_raw = true;

    core::IdleStrategy idle = core::IdleStrategy::Backoff;
    int cpu_core = -1, cpu_strategy = -1, cpu_recorder = -1, cpu_admin = -1; // -1 不绑

    std::vector<VenueSettings> venues;
    std::map<std::uint32_t, AccountSettings> accounts;

    // 试编模块时拉起的程序，就是 trader 自己。不从配置文件里读；测试程序不是 trader，才要另外指定
    std::string program = self_path();

    std::string sha256; // 配置文件和 refdata 一起算。重放核心日志时要求相同

    const core::Instrument* instrument(std::uint32_t id) const;
    // 账户所在的场所。账户和场所都核对过，一定有。
    const VenueSettings& venue_of(std::uint32_t account) const;
    // 交给网关的行情配置。now 所在的这一分钟往前数。
    venues::MarketConfig market_of(const VenueSettings& v, std::int64_t now_ns) const;
};

// 相对路径按当前目录算。
Config load_config(const std::string& path);

// 策略占用的账户怎么配：资金、杠杆来自批准过的清单，其余来自本机配置。
// 限额和回测同一个口径：以「资金 × 杠杆」为基准留一倍余量。配不出来抛 std::invalid_argument。
oms::AccountConfig make_account(const Config& config, const AccountSpec& spec);

} // namespace quant::trader

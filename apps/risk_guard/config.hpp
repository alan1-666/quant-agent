#pragma once

// risk_guard 的配置和存盘。样例是 config/guard.example.json。
//
//   state_dir         自己的状态，不和 trader 共用
//   port              /metrics、/state、/cmd，只听 127.0.0.1。默认 8089
//   trader_port       触发时告诉 trader 停机的那个端口。默认 8088
//   interval_seconds  隔多久查一次，默认 5
//   refdata           品种表，只有 Uniswap 账户用（池子的参数交易所查不到）
//   accounts[]
//     account_id      和 trader 配置里的同一个号，通知停机时用
//     venue           binance_um、hyperliquid、uniswap_v3_arb
//     symbols         白名单。账户里出现别的品种的持仓就触发
//     max_exposure    全部持仓的市值上限，美元。必填：它取决于你放了多少钱，没有合理的默认值
//     day_loss        当日亏损的比例，默认 "0.05"
//     price_band      平仓时最多比现价差多少，默认 "0.005"。对手单不够、没平完就翻倍
//     price_band_max  放宽到这里为止，默认 "0.05"
//     options、gateway  场所的选项和凭证，写法和 trader 一样（apps/common/venue_config.hpp），
//                       不用写 leverage。几个 Hyperliquid 账户共用一份限频，
//                       weight_per_minute 要写成一样的

#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "quant/core/fixed.hpp"
#include "quant/core/msg.hpp"
#include "venue.hpp"

namespace quant::guard {

struct AccountConfig {
    std::uint32_t id{};
    core::Venue venue{};
    std::set<std::string> symbols;
    core::Money max_exposure{};
    std::int64_t day_loss = 5'000'000; // 比例都是 10^-8
    std::int64_t band = 500'000, band_max = 5'000'000;
    // 正好含一个账户。make_venues 之后是空的
    std::variant<venues::binance::Config, venues::hyperliquid::Config, venues::uniswap_v3::Config>
        gateway;
};

struct Config {
    std::string state_dir;
    std::uint16_t port = 8089, trader_port = 8088;
    std::chrono::milliseconds interval{5'000};
    // 下面三个不在配置里，测试改短
    std::chrono::milliseconds retry{1'000};     // 平仓之后隔多久去看结果
    std::chrono::milliseconds patience{15'000}; // 一次查询这么久没有回答就算失败
    std::chrono::milliseconds recheck{60'000};  // 核对没通过，隔多久再来；通过了就隔它的 60 倍
    std::vector<AccountConfig> accounts;
};

// 不对就抛，信息里不含凭证。凭证文件在这里读，不联网。
Config load_config(const std::string& path);

// 凭证从 config 里移走，不留第二份。
std::vector<std::unique_ptr<Venue>> make_venues(asio::io_context& io, asio::ssl::context& tls,
                                                Config& config);

// --check 用：把 make_venues 走一遍再扔掉，它会拒绝的（凭证的格式、节点地址、限频、坏了的流水）
// 现在就抛。不联网。流水文件拿拷贝来试：正式的守护可能正开着它，文件有锁。
void try_venues(Config config);

// 一个账户要跨重启记住的东西。
struct Mark {
    std::int64_t day{};      // 参照点是哪一天的：1970-01-01 起的第几天（UTC）
    core::Money day_start{}; // 参照点。0 是还没有
    bool tripped{};
    std::string reason;
    std::int64_t tripped_ns{};
    bool operator==(const Mark&) const = default;
};
using Marks = std::map<std::uint32_t, Mark>;

// 没有这个文件就是第一次启动，返回空的。读不出来、内容不对都抛：
// 当成没有，就等于把锁解开、把当天的亏损抹掉。
Marks load_marks(const std::string& path);
std::string to_json(const Marks& marks);

} // namespace quant::guard

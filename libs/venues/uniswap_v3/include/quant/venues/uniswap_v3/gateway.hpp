#pragma once

// Arbitrum 上 Uniswap v3 现货的网关（架构文档 §16.4）。讲解在 docs/notes/uniswap-gateway.md。
//
// 链上没有订单簿，和 venues/gateway.hpp 里的约定对应起来是这样：
//   只收 Ioc。一张单就是一笔链上交易，全部成交或者全部不成交，没有部分成交。
//   交易发出去之后撤不回来。Cancel 对还没签名的单有效；已经发出的回 UnknownOrder，
//   最终的成交或撤销照常会到。没有死人开关，靠交易自带的截止时间：过了就不可能再成交。
//   一个账户同时只有一笔在途。Snapshot 排在它后面回答，所以快照里不会漏掉在途的成交。
//   节点答不上来，或者链不出新块了，报场所 Unavailable。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "quant/venues/gateway.hpp"

namespace quant::venues::uniswap_v3 {

struct Account {
    std::uint32_t account_id{};
    std::string private_key{}; // 十六进制。只用来构造，之后清零
};

struct Config {
    venues::MarketConfig market{}; // 只支持一个品种，就是下面这个池子

    // 节点的完整地址，可能带密钥，不会出现在日志里。第一个是主节点，出错就换下一个。
    // 只有本机地址可以用 http://。
    std::vector<std::string> nodes{"https://arb1.arbitrum.io/rpc"};
    std::uint64_t chain_id = 42161;
    std::string pool = "0xC6962004f452bE9203591991D15f6b388e09E8D0";   // WETH/USDC 0.05%
    std::string router = "0x68b3465833fb72A70ecDF485E0e4C7bD8665Fc45"; // SwapRouter02
    std::string base = "0x82aF49447D8a07e3bd95BD0d56f35241523fBab1";   // WETH，池子的 token0
    std::string quote = "0xaf88d065e77c8cC2239327C5EDb3A432268e5831";  // USDC，池子的 token1

    std::vector<Account> accounts{}; // 可以为空：只要行情
    // 每个账户在这里有一个流水文件：交易先记下来、落了盘才发。有账户就必须给，目录要已经存在。
    std::string journal_dir{};

    // 钱包的限额（libs/risk 的 wallet.hpp）。授权按代币的最小单位。
    // 卖出一单的数量超过 max_allowance_base 会被拒，所以它要大于可能持有的数量。
    // Client::flatten 会自己按它切成几次。
    std::uint64_t max_allowance_base = 18'000'000'000'000'000'000ULL; // 18 WETH，64 位几乎放满
    std::uint64_t max_allowance_quote = 20'000'000'000;               // 2 万 USDC
    std::uint64_t max_gas_fee_wei = 2'000'000'000'000'000; // 单笔最坏的 gas 费，0.002 ETH
    std::uint64_t max_gas_units = 3'000'000;
    // 地址里的全部资产，包括付 gas 的 ETH。超过就不再买入。
    // 核心那边的 RealtimeLimits::max_funds 看不到 gas 用的 ETH，所以这里再查一遍。
    core::Money max_funds = 20'000 * core::kMoneyOne;

    std::int64_t confirmations = 4;     // K 线只用落后链头这么多块的事件，最多 50
    std::int64_t log_chunk = 20'000;    // 补历史时一次拉多少块，超过节点的限制会自动减半
    std::int64_t calls_per_second = 30; // 对每个节点的限频。补历史时下单和查单优先
    std::int64_t poll_ms = 1'000;
    std::int64_t request_timeout_ms = 10'000;
    std::int64_t max_head_lag_s = 15; // 链头的时间比本机慢这么多，算节点落后或者链停了
    std::int64_t deadline_s = 60;     // 交易的截止时间，按链上的时钟
    std::int64_t receipt_poll_ms = 250;
    std::int64_t resend_after_ms = 10'000; // 这么久没上链就提价重发
    int max_bumps = 3;                     // 最多提价几次
};

// 配置不合理、流水文件打不开或者内容坏了，都抛异常。
std::unique_ptr<venues::Gateway> make_gateway(Config config);

} // namespace quant::venues::uniswap_v3

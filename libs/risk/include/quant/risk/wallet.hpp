#pragma once

// 链上钱包的规则（架构文档 §16.4）。链上没有「只能交易不能提币」的钱包，私钥泄露资金就没了，
// 合约出问题时授权出去的额度也会被拿走。所以每一笔交易在签名之前都要过这里。
// 全是纯函数。地址的资金上限在 RealtimeLimits::max_funds，超过后只许减仓。

#include <array>
#include <cstdint>

namespace quant::risk {

using Address = std::array<std::uint8_t, 20>;
using Uint256 = std::array<std::uint8_t, 32>; // 大端，和 ABI 编码里的字节一样
using Wei = unsigned __int128;

enum class WalletVerdict : std::uint8_t {
    Ok,
    WrongSpender,      // 授权给了不是路由合约的地址
    AllowanceTooLarge, // 授权额度超过上限，无限授权也在这里拦下
    GasTooExpensive,   // 最坏情况下的 gas 费超过单笔上限
    InsufficientGas,   // 原生币不够付这笔的转账金额加最坏情况的 gas 费
};
const char* to_string(WalletVerdict v);

// approve(spender, amount)。amount 是调用参数的原值，上限按代币自己的最小单位给。
// 上限是 64 位，所以配置里写不出「无限」。18 位小数的代币最多到约 18.4 个，超过要改宽。
WalletVerdict check_approve(const Address& router, std::uint64_t max_allowance,
                            const Address& spender, const Uint256& amount);

// 一笔交易的费用。最坏情况 = gas 上限 × 每单位最高价（EIP-1559 的 maxFeePerGas）。
struct TxCost {
    std::uint64_t gas_limit{};
    std::uint64_t max_fee_per_gas{}; // wei
    Wei value{};                     // 随交易转出的原生币
};
WalletVerdict check_gas(std::uint64_t max_gas_fee_wei, Wei native_balance, const TxCost& tx);

} // namespace quant::risk

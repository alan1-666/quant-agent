#include "quant/risk/wallet.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

using namespace quant::risk;

namespace {
Uint256 u256(std::uint64_t v) {
    Uint256 out{};
    for (int i = 0; i < 8; ++i)
        out[31 - static_cast<unsigned>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
    return out;
}
const Address kRouter{1, 2, 3};
constexpr std::uint64_t kGwei = 1'000'000'000, kEther = kGwei * kGwei;
} // namespace

TEST(Wallet, AllowanceIsCappedAndNeverUnlimited) {
    const std::uint64_t cap = 1'000'000'000; // 1000 USDC（6 位小数）
    EXPECT_EQ(check_approve(kRouter, cap, kRouter, u256(cap)), WalletVerdict::Ok);
    EXPECT_EQ(check_approve(kRouter, cap, kRouter, u256(0)), WalletVerdict::Ok); // 撤销授权
    EXPECT_EQ(check_approve(kRouter, cap, kRouter, u256(cap + 1)),
              WalletVerdict::AllowanceTooLarge);

    Uint256 unlimited;
    unlimited.fill(0xff); // 2^256 − 1，钱包和前端常用的「无限授权」
    // 哪怕上限配成 64 位的最大值，无限授权也过不去
    EXPECT_EQ(check_approve(kRouter, std::numeric_limits<std::uint64_t>::max(), kRouter, unlimited),
              WalletVerdict::AllowanceTooLarge);
    // 只有高位非零：低 64 位是 0，不能只看低位
    for (std::size_t i = 0; i < 24; ++i) {
        Uint256 high{};
        high[i] = 1;
        EXPECT_EQ(check_approve(kRouter, cap, kRouter, high), WalletVerdict::AllowanceTooLarge);
    }
}

TEST(Wallet, OnlyTheRouterMayBeApproved) {
    Address other = kRouter;
    other[19] = 1;
    EXPECT_EQ(check_approve(kRouter, 100, other, u256(1)), WalletVerdict::WrongSpender);
}

TEST(Wallet, GasFeeIsCappedPerTransaction) {
    TxCost tx{.gas_limit = 300'000, .max_fee_per_gas = kGwei / 10, .value = 0}; // 3×10^13 wei
    const std::uint64_t fee = 30'000 * kGwei;
    EXPECT_EQ(check_gas(fee, kEther, tx), WalletVerdict::Ok);
    EXPECT_EQ(check_gas(fee - 1, kEther, tx), WalletVerdict::GasTooExpensive);
    // 乘积超过 64 位时不能回绕成一个小数
    tx = {
        .gas_limit = std::uint64_t{1} << 40, .max_fee_per_gas = std::uint64_t{1} << 40, .value = 0};
    EXPECT_EQ(check_gas(fee, kEther, tx), WalletVerdict::GasTooExpensive);
}

TEST(Wallet, NativeBalanceMustCoverGasAndValue) {
    const std::uint64_t fee = 30'000 * kGwei, cap = kEther;
    TxCost tx{.gas_limit = 300'000, .max_fee_per_gas = kGwei / 10, .value = 0};
    EXPECT_EQ(check_gas(cap, fee, tx), WalletVerdict::Ok);
    EXPECT_EQ(check_gas(cap, fee - 1, tx), WalletVerdict::InsufficientGas);
    tx.value = 5;
    EXPECT_EQ(check_gas(cap, fee + 5, tx), WalletVerdict::Ok);
    EXPECT_EQ(check_gas(cap, fee + 4, tx), WalletVerdict::InsufficientGas);
    tx.value = ~Wei{0}; // 加起来会溢出的值
    EXPECT_EQ(check_gas(cap, fee, tx), WalletVerdict::InsufficientGas);
}

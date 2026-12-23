#include "quant/risk/wallet.hpp"

#include <cstddef>

namespace quant::risk {

WalletVerdict check_approve(const Address& router, std::uint64_t max_allowance,
                            const Address& spender, const Uint256& amount) {
    if (spender != router)
        return WalletVerdict::WrongSpender;
    std::uint64_t low = 0;
    for (std::size_t i = 0; i < amount.size(); ++i) {
        if (i < amount.size() - 8) {
            if (amount[i] != 0)
                return WalletVerdict::AllowanceTooLarge;
        } else {
            low = low << 8 | amount[i];
        }
    }
    return low > max_allowance ? WalletVerdict::AllowanceTooLarge : WalletVerdict::Ok;
}

WalletVerdict check_gas(std::uint64_t max_gas_fee, Wei balance, const TxCost& tx) {
    Wei fee = static_cast<Wei>(tx.gas_limit) * tx.max_fee_per_gas;
    if (fee > max_gas_fee)
        return WalletVerdict::GasTooExpensive;
    // 写成减法：value 是外面传来的，加上去可能溢出
    if (tx.value > balance || fee > balance - tx.value)
        return WalletVerdict::InsufficientGas;
    return WalletVerdict::Ok;
}

const char* to_string(WalletVerdict v) {
    switch (v) {
    case WalletVerdict::Ok:
        return "ok";
    case WalletVerdict::WrongSpender:
        return "wrong_spender";
    case WalletVerdict::AllowanceTooLarge:
        return "allowance_too_large";
    case WalletVerdict::GasTooExpensive:
        return "gas_too_expensive";
    case WalletVerdict::InsufficientGas:
        return "insufficient_gas";
    }
    return "?";
}

} // namespace quant::risk

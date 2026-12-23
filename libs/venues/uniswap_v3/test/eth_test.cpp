#include "eth.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "fake_chain.hpp"
#include "quant/sim/sim.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;
using namespace quant::venues::uniswap_v3::test;
using core::OrderKind;
using core::OrderStatus;
using core::Side;

namespace {

Int dec(const std::string& s) {
    return Int(s);
}

} // namespace

// 夹具由 eth-abi 和 eth-account 生成，要逐字节相等。
TEST(Eth, CalldataAndSignatureMatchReference) {
    const evm::PrivateKey key(evm::keccak256("quant-uniswap-test-key").be);
    std::istringstream in(fixture("calldata.txt"));
    std::string side, amount, limit, to, data, hash, raw;
    std::uint64_t deadline = 0, nonce = 0, fee = 0, tip = 0, gas = 0;
    int n = 0;
    while (in >> side >> deadline >> amount >> limit >> to >> nonce >> fee >> tip >> gas >> data >>
           hash >> raw) {
        ++n;
        const Bytes got = swap_data({.side = side == "buy" ? Side::Buy : Side::Sell,
                                     .base = kWeth,
                                     .quote = kUsdc,
                                     .recipient = Address::parse(to),
                                     .fee_ppm = 500,
                                     .amount = dec(amount),
                                     .limit = dec(limit),
                                     .deadline_s = deadline});
        EXPECT_EQ(evm::to_hex(got), data);
        const evm::SignedTx tx = evm::sign({.chain_id = 42161,
                                            .nonce = nonce,
                                            .max_priority_fee = U256::of(tip),
                                            .max_fee = U256::of(fee),
                                            .gas_limit = gas,
                                            .to = kRouter,
                                            .value = {},
                                            .data = got},
                                           key);
        EXPECT_EQ(tx.hash.hex(), hash);
        EXPECT_EQ(evm::to_hex(tx.raw), raw);
    }
    EXPECT_EQ(n, 20);
}

// 主网上真实的几笔兑换：编码和当时上链的一样，回执里取出来的数量也对。
TEST(Eth, RealTransactions) {
    const json all = json::parse(fixture("receipts.json"));
    ASSERT_EQ(all.size(), 4U);
    auto receipt = [&](std::size_t i, simdjson::dom::parser& parser) {
        const std::string text = all[i]["receipt"].dump();
        return parse_receipt(parser.parse(text), kPool,
                             Address::parse(all[i]["receipt"]["from"].get<std::string>()));
    };
    auto input_word = [&](std::size_t i, std::size_t byte) {
        const Bytes data = evm::from_hex(all[i]["input"].get<std::string>());
        return int_of(ByteView(data).subspan(byte, 32));
    };
    simdjson::dom::parser parser;

    // 第一笔是卖 WETH，第二笔是用固定的 USDC 买 WETH。两笔都是 exactInputSingle，
    // 所以第二笔把两个币对调来编
    for (std::size_t i : {0U, 1U}) {
        const Receipt r = receipt(i, parser);
        EXPECT_TRUE(r.success);
        ASSERT_EQ(r.swaps.size(), 1U);
        const std::size_t inner = 4 + 5 * 32 + 4;
        const Bytes data =
            swap_data({.side = Side::Sell,
                       .base = i == 0 ? kWeth : kUsdc,
                       .quote = i == 0 ? kUsdc : kWeth,
                       .recipient = Address::parse(all[i]["receipt"]["from"].get<std::string>()),
                       .fee_ppm = 500,
                       .amount = input_word(i, inner + 4 * 32),
                       .limit = input_word(i, inner + 5 * 32),
                       .deadline_s = static_cast<std::uint64_t>(input_word(i, 4))});
        EXPECT_EQ(evm::to_hex(data), all[i]["input"].get<std::string>());
        const __int128 in = i == 0 ? r.swaps[0].amount0 : r.swaps[0].amount1;
        const __int128 out = i == 0 ? r.swaps[0].amount1 : r.swaps[0].amount0;
        EXPECT_EQ(Int(in), input_word(i, inner + 4 * 32));
        EXPECT_GE(Int(-out), input_word(i, inner + 5 * 32));
    }
    const Receipt sell = receipt(0, parser);
    EXPECT_EQ(sell.hash.hex(),
              "0x1e1056f2d64160bd5ed491d3ac7654e69f1a818385f7208427fc240a6022856f");
    EXPECT_EQ(sell.block, 535999893U);
    EXPECT_EQ(sell.gas_wei, Int(0x20c16) * 0x1312d00);
    EXPECT_TRUE(sell.swaps[0].amount1 == -0x1bc45f5); // 和回执里 USDC 的 Transfer 一致

    const Receipt failed = receipt(2, parser);
    EXPECT_FALSE(failed.success);
    EXPECT_TRUE(failed.swaps.empty());
    EXPECT_EQ(failed.gas_wei, Int(0x31dc1) * 0x1865064);

    // 第四笔里有一次 exactOutputSingle（指定买到 370 USDC）
    const Bytes data =
        swap_data({.side = Side::Buy,
                   .base = kUsdc,
                   .quote = kWeth,
                   .recipient = Address::parse("0x16e00e2643e1f86762ced9f214261fd6bbabf5a2"),
                   .fee_ppm = 500,
                   .amount = 370'000'000,
                   .limit = dec("249213176450097129"),
                   .deadline_s = 1});
    const std::string call = evm::to_hex(ByteView(data).subspan(4 + 5 * 32, 4 + 7 * 32)).substr(2);
    EXPECT_NE(all[3]["input"].get<std::string>().find(call), std::string::npos);
    EXPECT_TRUE(receipt(3, parser).swaps.at(0).amount1 == -370'000'000);
    // 收款人不是我们的，不算我们的成交
    const std::string text = all[0]["receipt"].dump();
    EXPECT_TRUE(parse_receipt(parser.parse(text), kPool, kRouter).swaps.empty());
}

// 同样的池子、同样的单，记账结果要和回测的成交模型一模一样。
TEST(Eth, AccountingMatchesSimulator) {
    core::Instrument i = weth_usdc();
    i.pool.gas_units = 150'000;
    const std::int64_t price = 15'173'718, gas_price = 20'178'000;
    const Int sqrt_price = sqrt(Int((Int(price) << 192) / ten_to(16)));
    const Int liquidity = Int(1) << 60;
    int filled = 0;
    for (std::int64_t qty : {1, 40, 333, 9'999, 12'345, 700'000}) {
        for (Side side : {Side::Buy, Side::Sell}) {
            const core::OrderRequest o{.cl_id = 1,
                                       .instrument_id = i.id,
                                       .side = side,
                                       .kind = OrderKind::Ioc,
                                       .price = side == Side::Buy ? price + price / 100
                                                                  : price - price / 100,
                                       .qty = qty,
                                       .reduce_only = false};
            core::Instrument small = i;
            small.min_notional = 0;
            sim::Sim sim({&small, 1}, {.initial_cash = 10'000'000 * core::kMoneyOne});
            std::vector<core::ExecReport> out;
            sim::Bar bar{.open_time_ns = 0,
                         .open = price,
                         .high = price,
                         .low = price,
                         .close = price,
                         .liquidity = std::ldexp(1.0, 60),
                         .gas_price_wei = gas_price};
            sim.on_bar(i.id, bar, out);
            if (side == Side::Sell) { // 先有货才能卖
                core::OrderRequest first = o;
                first.side = Side::Buy;
                first.price = price * 2;
                first.qty = qty;
                sim.submit(first, 0, out);
                sim.on_bar(i.id, bar, out);
                if (sim.position(i.id) != qty)
                    continue;
            }
            const core::Money cash = sim.cash();
            out.clear();
            sim.submit(o, 0, out);
            sim.on_bar(i.id, bar, out);
            ASSERT_FALSE(out.empty());
            const core::ExecReport want = out.back();
            const Quote q = quote_order(small, o, sqrt_price, liquidity);
            ASSERT_EQ(q.too_far, want.reason == core::RejectReason::ImpactTooLarge) << qty;
            if (q.too_far)
                continue;
            ASSERT_EQ(want.status, OrderStatus::Filled) << qty;
            ++filled;
            const Fill f = settle(i, side, qty, q.quote_units);
            const core::Money gas = gas_cost(i, Int(150'000) * gas_price, price);
            EXPECT_EQ(f.price, want.fill_price) << qty;
            EXPECT_EQ(f.pool_fee + gas, want.fee) << qty;
            // 现金的变动正好是链上付出或收到的 USDC，外加 gas
            const core::Money usd = to_i64(q.quote_units) * 100;
            EXPECT_EQ(sim.cash() - cash, (side == Side::Buy ? -usd : usd) - gas) << qty;
        }
    }
    EXPECT_GE(filled, 8);
}

// 流动性几乎刚好够：价格会被推到天上，是拒单，不是崩溃。
TEST(Eth, NearlyExhaustedLiquidityIsTooFar) {
    const core::Instrument i = weth_usdc();
    core::OrderRequest o{.cl_id = 1,
                         .instrument_id = 3,
                         .side = Side::Buy,
                         .kind = OrderKind::Ioc,
                         .price = 1,
                         .qty = 1'000,
                         .reduce_only = false};
    // 池子里的 WETH 是 L × 2^96 ÷ √价格，取比要买的多一点点的 L
    const Int edge = base_units(i, o.qty) * kSqrtPrice / (Int(1) << 96);
    for (int extra = 0; extra < 5; ++extra)
        EXPECT_TRUE(quote_order(i, o, kSqrtPrice, edge + extra).too_far) << extra;
    EXPECT_TRUE(quote_order(i, o, kSqrtPrice, 0).too_far);
    EXPECT_TRUE(quote_order(i, o, (Int(1) << 150) + 1, (Int(1) << 64) + 1).too_far);
    EXPECT_FALSE(quote_order(i, o, kSqrtPrice, Int(1) << 70).too_far);
}

// 限额往保护我们的方向取整。
TEST(Eth, LimitsRoundToProtectUs) {
    core::Instrument i = weth_usdc();
    core::OrderRequest o{.cl_id = 1,
                         .instrument_id = 3,
                         .side = Side::Buy,
                         .kind = OrderKind::Ioc,
                         .price = 15'173'719,
                         .qty = 33,
                         .reduce_only = false};
    // 1517.3719 × 0.0033 = 5.00732727
    EXPECT_EQ(limit_units(i, o), 5'007'327);
    o.side = Side::Sell;
    EXPECT_EQ(limit_units(i, o), 5'007'328);
    EXPECT_EQ(base_units(i, 33), dec("3300000000000000"));
}

TEST(Eth, ConversionsRefuseOverflow) {
    EXPECT_EQ(to_u256((Int(1) << 256) - 1).hex(), "0x" + std::string(64, 'f'));
    EXPECT_THROW(to_u256(Int(1) << 256), std::overflow_error);
    EXPECT_EQ(to_i64(Int(std::numeric_limits<std::int64_t>::max())),
              std::numeric_limits<std::int64_t>::max());
    EXPECT_THROW(to_i64(Int(1) << 63), std::overflow_error);
    EXPECT_EQ(to_int(U256{}), 0);
    EXPECT_EQ(quantity(0), "0x0");
    EXPECT_THROW(price_fixed(Int(1), weth_usdc()), std::overflow_error); // 小到是 0
    EXPECT_THROW(price_fixed(Int(1) << 159, weth_usdc()), std::overflow_error);
}

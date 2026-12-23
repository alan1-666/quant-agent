#include "quant/venues/uniswap_v3/client.hpp"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <sys/resource.h>

#include "fake_chain.hpp"
#include "rpc.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;
using namespace quant::venues::uniswap_v3::test;
using namespace std::chrono_literals;
using core::OrderKind;
using core::OrderRequest;
using core::OrderStatus;
using core::RejectReason;
using core::Side;
namespace asio = boost::asio;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kPrice = 15'171'000; // 比 kSqrtPrice 的池内价格略低一点点
const std::string kKey = evm::keccak256("quant-uniswap-test-key").hex();

class ClientTest : public net::test::NetTest {
protected:
    FakeChain chain;
    FakeNode a{chain}, b{chain};
    std::unique_ptr<net::test::Server> server_a, server_b;
    fs::path dir;
    Config config;
    std::unique_ptr<Client> client;
    std::vector<core::Msg> got;
    Address me = evm::PrivateKey::from_hex(kKey).address();
    std::uint64_t next_id = 1;
    asio::steady_timer miner{io};

    void SetUp() override {
        dir = fs::path(testing::TempDir()) /
              ("client-" +
               std::string(testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        chain.genesis(core::utc_now_ns() / 1'000'000'000 - 1, kSqrtPrice);
        FakeChain::Wallet& w = chain.wallet(me);
        w.nonce = 7;
        w.eth = Int(1) << 57; // 0.14 ETH
        w.usdc = 5'000'000'000;
        w.weth = Int(2) * boost::multiprecision::pow(Int(10), 18);
        server_a = std::make_unique<net::test::Server>(io, nullptr, a.script());
        server_b = std::make_unique<net::test::Server>(io, nullptr, b.script());
        config.market.instruments = {weth_usdc()};
        config.nodes = {url(*server_a)};
        config.accounts = {{.account_id = 9, .private_key = kKey}};
        config.journal_dir = dir.string();
        config.receipt_poll_ms = 2;
        config.resend_after_ms = 60;
        config.request_timeout_ms = 2'000;
        config.calls_per_second = 1'000'000;
        mine_every(5ms);
    }
    void TearDown() override {
        if (client)
            client->stop();
        client.reset();
        fs::remove_all(dir);
    }
    static std::string url(const net::test::Server& s) {
        return "http://127.0.0.1:" + std::to_string(s.endpoint().port) + "/secret-path-key";
    }
    void mine_every(std::chrono::milliseconds t) {
        miner.expires_after(t);
        miner.async_wait([this, t](boost::system::error_code ec) {
            if (ec)
                return;
            chain.mine();
            mine_every(t);
        });
    }

    Client& make() {
        client.reset(); // 先放开流水文件的锁
        client = std::make_unique<Client>(io, tls, config, 9);
        return *client;
    }
    Client& c() { return client ? *client : make(); }

    Client::Report report() {
        return [this](const core::Msg& m) { got.push_back(m); };
    }
    // 起一个操作，不等它。
    std::shared_ptr<bool> spawn(asio::awaitable<void> op) {
        auto done = std::make_shared<bool>(false);
        asio::co_spawn(io, std::move(op), [done](std::exception_ptr e) {
            *done = true;
            try {
                if (e)
                    std::rethrow_exception(e);
            } catch (const boost::system::system_error&) { // 停机
            }
        });
        return done;
    }
    void finish(const std::shared_ptr<bool>& done) {
        ASSERT_TRUE(run_until([&] { return *done; }));
    }
    template <class T> T run(asio::awaitable<T> op) {
        std::optional<T> out;
        std::exception_ptr error;
        asio::co_spawn(io, std::move(op), [&](std::exception_ptr e, T v) {
            error = e;
            out = std::move(v);
        });
        EXPECT_TRUE(run_until([&] { return out.has_value(); }));
        if (error)
            std::rethrow_exception(error);
        return *out;
    }

    OrderRequest order(Side side, std::int64_t qty = 1'000) {
        const std::int64_t band = kPrice / 100;
        return {.cl_id = next_id++,
                .instrument_id = 3,
                .side = side,
                .kind = OrderKind::Ioc,
                .price = side == Side::Buy ? kPrice + band : kPrice - band,
                .qty = qty,
                .reduce_only = false};
    }
    void execute(const OrderRequest& o) { finish(spawn(c().execute(o, report()))); }

    // 最后一条回报；顺便核对除了 New 之外只有这一条结果。
    core::ExecReport result() {
        int finals = 0;
        core::ExecReport last;
        for (const core::Msg& m : got) {
            const auto* e = std::get_if<core::Exec>(&m);
            if (!e) {
                ADD_FAILURE() << "不是 Exec";
                continue;
            }
            EXPECT_EQ(e->account_id, 9U);
            last = e->report;
            if (last.status != OrderStatus::New)
                ++finals;
        }
        EXPECT_EQ(finals, 1);
        got.clear();
        return last;
    }
    int sends() { return a.count["eth_sendRawTransaction"] + b.count["eth_sendRawTransaction"]; }
    core::Money gas(std::int64_t price) const {
        const core::Instrument i = weth_usdc();
        const Int cost = Int(chain.gas_used) * 20'000'000 * price * 10'000;
        const Int unit = boost::multiprecision::pow(Int(10), 18);
        (void)i;
        return static_cast<core::Money>(Int((cost + unit - 1) / unit));
    }
};

core::Money value(std::int64_t price, std::int64_t qty) {
    return core::notional(price, 4, qty, 4);
}

} // namespace

// 买入：先授权正好够用的额度，再兑换。账和链上的余额对得上，一个最小单位都不差。
TEST_F(ClientTest, BuyApprovesExactlyThenFills) {
    const Wallet before = run(c().wallet());
    EXPECT_EQ(before.cash, 5'000 * core::kMoneyOne);
    EXPECT_EQ(before.position, 20'000);
    EXPECT_EQ(before.equity, before.cash + value(before.price, 20'000));
    EXPECT_GT(before.gas_balance, 0);

    const OrderRequest o = order(Side::Buy);
    std::optional<Int> approved;
    a.before = [&](const std::string&) {
        if (!approved && chain.wallet(me).allowance[kUsdc] > 0)
            approved = chain.wallet(me).allowance[kUsdc];
    };
    execute(o);
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(std::get<core::Exec>(got[0]).report.status, OrderStatus::New);
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Filled);
    EXPECT_EQ(r.cl_id, o.cl_id);
    EXPECT_EQ(r.instrument_id, 3U);
    EXPECT_EQ(r.side, Side::Buy);
    EXPECT_FALSE(r.is_maker);
    EXPECT_EQ(r.fill_qty, 1'000);
    EXPECT_EQ(sends(), 2); // 授权一笔，兑换一笔
    ASSERT_TRUE(approved);
    EXPECT_EQ(*approved, value(o.price, o.qty) / 100); // 正好是最多要付的

    const Wallet after = run(c().wallet());
    EXPECT_EQ(after.position, 21'000);
    // 回报里的手续费含两笔 gas，gas 是用 ETH 付的，不在 USDC 里
    EXPECT_EQ(before.cash - after.cash,
              value(r.fill_price, r.fill_qty) + r.fee - 2 * gas(before.price));
    EXPECT_LT(after.gas_balance, before.gas_balance);
}

// 额度够的时候不再授权。
TEST_F(ClientTest, SellUsesExistingAllowance) {
    chain.wallet(me).allowance[kWeth] = chain.wallet(me).weth;
    const Wallet before = run(c().wallet());
    execute(order(Side::Sell));
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Filled);
    EXPECT_EQ(sends(), 1);
    const Wallet after = run(c().wallet());
    EXPECT_EQ(after.position, 19'000);
    EXPECT_EQ(after.cash - before.cash,
              value(r.fill_price, r.fill_qty) - r.fee + gas(before.price));
}

TEST_F(ClientTest, RejectsBeforeSpendingAnything) {
    using R = RejectReason;
    const auto check = [&](OrderRequest o, R reason, const char* what) {
        execute(o);
        const core::ExecReport r = result();
        EXPECT_EQ(r.status, OrderStatus::Rejected) << what;
        EXPECT_EQ(r.reason, reason) << what;
        EXPECT_EQ(r.fee, 0) << what;
    };
    const auto with = [&](auto change, Side side = Side::Buy) {
        OrderRequest o = order(side);
        change(o);
        return o;
    };
    check(with([](auto& o) { o.instrument_id = 4; }), R::UnknownInstrument, "品种");
    check(with([](auto& o) { o.kind = OrderKind::PostOnly; }), R::PoolHasNoBook, "挂单");
    check(with([](auto& o) { o.price = 0; }), R::BadPrice, "价格");
    check(with([](auto& o) { o.qty = -5; }), R::BadQty, "数量");
    check(with([](auto& o) { o.qty = 1; }), R::BelowMinNotional, "太小");
    check(with([](auto& o) { o.qty = INT64_MAX; }), R::BadQty, "溢出");
    check(with([](auto& o) { o.qty = 90'000; }), R::InsufficientFunds, "USDC 不够");
    check(with([](auto& o) { o.qty = 90'000; }, Side::Sell), R::InsufficientFunds, "WETH 不够");
    check(with([](auto& o) { o.price = kPrice / 2; }), R::None, "已经越过保护价");

    FakeChain::Wallet& w = chain.wallet(me);
    chain.head().pool.liquidity >>= 7;
    check(order(Side::Buy, 10'000), R::ImpactTooLarge, "冲击");
    chain.head().pool.liquidity <<= 7;

    const Int eth = w.eth;
    chain.wallet(me).eth = 1'000;
    check(order(Side::Buy), R::InsufficientFunds, "没有 ETH 付 gas");
    chain.wallet(me).eth = eth;

    chain.head().base_fee = 50'000'000'000;
    check(order(Side::Buy), R::None, "gas 太贵");
    chain.head().base_fee = 20'000'000;

    // 同一个私钥在别处也在发交易
    Tx foreign;
    foreign.from = me;
    foreign.nonce = 7;
    chain.mempool = {foreign};
    chain.min_tip = 1'000;
    check(order(Side::Buy), R::None, "别人的交易在途");
    chain.mempool.clear();
    chain.min_tip = 0;

    config.max_allowance_quote = 1'000'000; // 1 USDC
    make();
    check(order(Side::Buy), R::None, "超过授权上限");
    config.max_allowance_quote = 20'000'000'000;
    config.max_funds = 8'000 * core::kMoneyOne; // 地址里有 8034 美元加 ETH
    make();
    check(order(Side::Buy), R::None, "资金超过上限");
    EXPECT_EQ(sends(), 0);
    EXPECT_EQ(chain.wallet(me).nonce, 7U);
    execute(order(Side::Sell)); // 超过上限仍然可以卖
    EXPECT_EQ(result().status, OrderStatus::Filled);
}

// 模拟的时候价格已经跑了：不发，不花 gas。
TEST_F(ClientTest, SimulationFailureIsRejected) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.before = [&](const std::string& method) {
        if (method == "eth_estimateGas" && chain.logs.empty())
            chain.foreign_swap(true, 200'000);
    };
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Rejected);
    EXPECT_EQ(sends(), 0);
}

// 演练：上链了但回滚。没有成交，gas 照付。
TEST_F(ClientTest, RevertCostsOnlyGas) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    const Wallet before = run(c().wallet());
    chain.force_revert = "Too much requested";
    execute(order(Side::Buy));
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_EQ(r.fill_qty, 0);
    EXPECT_EQ(r.fee, gas(before.price));
    EXPECT_EQ(run(c().wallet()).cash, before.cash);
}

// 授权成了，轮到兑换时价格已经跑了：报过 New 的单只能以撤销结束，授权的 gas 记在它头上。
TEST_F(ClientTest, PriceMovesAfterApproval) {
    const Wallet before = run(c().wallet());
    a.before = [&](const std::string&) {
        if (chain.wallet(me).allowance[kUsdc] > 0 && chain.logs.empty())
            chain.foreign_swap(true, 200'000);
    };
    const OrderRequest o = order(Side::Buy);
    execute(o);
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(std::get<core::Exec>(got[0]).report.status, OrderStatus::New);
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_EQ(r.fee, gas(before.price));
    EXPECT_EQ(sends(), 1);
    ASSERT_TRUE(c().lookup(o));
    EXPECT_EQ(std::get<core::Exec>(*c().lookup(o)).report.status, OrderStatus::Canceled);
}

// 授权那笔回滚了，这张单到此为止，不会接着去兑换。
TEST_F(ClientTest, FailedApprovalEndsTheOrder) {
    chain.force_revert = "nope";
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Canceled);
    EXPECT_EQ(sends(), 1);
}

// 演练：交易卡住。同一个 nonce 提价重发，内容不变，只成交一次。
TEST_F(ClientTest, StuckTransactionIsRepricedInPlace) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 3; // 第一次的优先费是 1，要提两次
    std::vector<Tx> seen;
    a.before = [&](const std::string& method) {
        if (method == "eth_getBlockByNumber" && !chain.mempool.empty() &&
            (seen.empty() || seen.back().hash != chain.mempool[0].hash))
            seen.push_back(chain.mempool[0]);
    };
    execute(order(Side::Buy));
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Filled);
    ASSERT_GE(seen.size(), 2U);
    for (std::size_t i = 1; i < seen.size(); ++i) {
        EXPECT_EQ(seen[i].nonce, 7U);
        EXPECT_EQ(seen[i].data, seen[0].data);
        EXPECT_EQ(seen[i].gas_limit, seen[0].gas_limit);
        EXPECT_GT(seen[i].tip, seen[i - 1].tip);
        EXPECT_GT(seen[i].max_fee, seen[i - 1].max_fee);
    }
    EXPECT_EQ(run(c().wallet()).position, 21'000);
}

// 一直上不了链：提价有次数上限，过了截止时间就算撤销。下一张单用同一个 nonce 顶掉它。
TEST_F(ClientTest, ExpiresThenNextOrderReplacesIt) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 1'000;
    config.max_bumps = 2;
    config.resend_after_ms = 20;
    const OrderRequest first = order(Side::Buy);
    auto done = spawn(c().execute(first, report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty() && chain.mempool[0].tip == 3; }));
    const int enough = a.requests + 60;
    ASSERT_TRUE(run_until([&] { return a.requests > enough; }));
    EXPECT_EQ(chain.mempool.at(0).tip, 3U); // 不再提了
    EXPECT_FALSE(*done);
    chain.mine(61);
    finish(done);
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_EQ(r.fee, 0);
    const auto again = c().lookup(first);
    ASSERT_TRUE(again);
    EXPECT_EQ(std::get<core::Exec>(*again).report.status, OrderStatus::Canceled);

    chain.min_tip = 4;
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Filled);
    EXPECT_EQ(chain.wallet(me).nonce, 8U);
    EXPECT_EQ(chain.wallet(me).weth, Int("2100000000000000000"));
}

// 过期的那笔抢在前面上了链（必然回滚），新的这笔就作废了。
TEST_F(ClientTest, ExpiredTransactionLandsInstead) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 1'000;
    const Wallet before = run(c().wallet());
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    const Tx old = chain.mempool[0];
    chain.mine(61);
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Canceled);

    done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return chain.mempool.at(0).hash != old.hash; }));
    chain.mempool = {old};
    chain.min_tip = 0;
    finish(done);
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_EQ(r.fee, gas(before.price));
    EXPECT_EQ(run(c().wallet()).position, 20'000);
}

// 私钥被别处用了，nonce 让别的交易占走。
TEST_F(ClientTest, NonceTakenByUnknownTransactionIsNotFound) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 1'000;
    const OrderRequest o = order(Side::Buy);
    auto done = spawn(c().execute(o, report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    chain.mempool.clear();
    chain.wallet(me).nonce = 8;
    finish(done);
    ASSERT_TRUE(std::holds_alternative<core::NotFound>(got.back()));
    EXPECT_EQ(std::get<core::NotFound>(got.back()).cl_id, o.cl_id);
    ASSERT_TRUE(c().lookup(o)); // 再查还是一样的回答
    EXPECT_TRUE(std::holds_alternative<core::NotFound>(*c().lookup(o)));
}

// 不知道发没发出去：不报 New，查单也不乱说。其实收下了，等上链就有结果。
TEST_F(ClientTest, LostReplyIsUnknownUntilMined) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 1'000;
    config.resend_after_ms = 100'000;
    a.send = FakeNode::Send::LoseReply;
    const OrderRequest o = order(Side::Buy);
    auto done = spawn(c().execute(o, report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    const int enough = a.requests + 10;
    ASSERT_TRUE(run_until([&] { return a.requests > enough; }));
    EXPECT_TRUE(got.empty());
    EXPECT_FALSE(c().lookup(o));
    EXPECT_FALSE(c().cancel(o.cl_id));
    chain.min_tip = 0;
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Filled);
    EXPECT_EQ(sends(), 1);
    EXPECT_FALSE(c().lookup(o)); // 成交报过了，不再报第二次
}

// 其实没收下：把同一笔再发一遍，哈希不变。
TEST_F(ClientTest, LostRequestIsRebroadcastUnchanged) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.send = FakeNode::Send::Swallow;
    config.max_bumps = 0;
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return sends() >= 3; }));
    EXPECT_TRUE(got.empty());
    a.send = FakeNode::Send::Normal;
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Filled);
    EXPECT_EQ(chain.wallet(me).nonce, 8U);
}

TEST_F(ClientTest, NodeRefusalIsRejected) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.send_error = "insufficient funds for gas * price + value";
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Rejected);
}

// 含糊的报错不能当成没发出去。
TEST_F(ClientTest, VagueErrorIsUnknown) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.send_error = "internal error";
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return sends() >= 2; }));
    EXPECT_TRUE(got.empty());
    a.send_error.clear();
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Filled);
}

// 演练：节点断开。主节点挂了用备用的；都挂了就等，恢复之后补上成交。
TEST_F(ClientTest, SurvivesNodeOutage) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    config.nodes.push_back(url(*server_b));
    a.down = true;
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Filled);
    EXPECT_EQ(b.count["eth_sendRawTransaction"], 1);

    chain.min_tip = 1'000;
    config.resend_after_ms = 100'000;
    make();
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    b.down = true;
    chain.min_tip = 0;
    ASSERT_TRUE(run_until([&] { return chain.mempool.empty(); })); // 断开期间成交了
    chain.mine();
    EXPECT_FALSE(*done);
    b.down = false;
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Filled);
}

// 读不到状态：什么都没发，明确拒绝。
TEST_F(ClientTest, NoNodeMeansRejected) {
    a.down = true;
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Rejected);
    EXPECT_THROW(run(c().wallet()), NodeError);
}

// 节点落后：成交之后，另一个节点还停在成交之前，它说的余额不能信。
TEST_F(ClientTest, IgnoresNodesBehindOurLastFill) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Filled);
    miner.cancel();
    a.lag = 3;
    std::optional<Wallet> w;
    asio::co_spawn(io, c().wallet(), [&](std::exception_ptr e, Wallet x) {
        ASSERT_FALSE(e);
        w = x;
    });
    const int asked = a.requests;
    ASSERT_TRUE(run_until([&] { return a.requests > asked + 1; })); // 问到旧的，不信，再问
    EXPECT_FALSE(w);
    a.lag = 0;
    ASSERT_TRUE(run_until([&] { return w.has_value(); }));
    EXPECT_EQ(w->position, 21'000);
}

// 演练：重启时有在途交易。只查不重发。
TEST_F(ClientTest, ResumesInFlightTransactionAfterRestart) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    chain.min_tip = 1'000;
    const OrderRequest o = order(Side::Buy);
    auto done = spawn(c().execute(o, report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty() && !got.empty(); }));
    client->stop();
    finish(done);
    got.clear();

    make();
    execute(order(Side::Buy)); // 没查清楚之前不许下新的
    EXPECT_EQ(result().status, OrderStatus::Rejected);
    chain.min_tip = 0;
    const int sent = sends();
    finish(spawn(c().resume(report())));
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Filled);
    EXPECT_EQ(r.cl_id, o.cl_id);
    EXPECT_EQ(r.fill_qty, o.qty);
    EXPECT_EQ(sends(), sent);

    make(); // 再重启一次，没有要接着查的了
    finish(spawn(c().resume(report())));
    EXPECT_TRUE(got.empty());
    execute(o);
    EXPECT_EQ(result().reason, RejectReason::DuplicateId); // 旧编号不会再发一次
}

// 记下来了，还没发出去就死了：等它过期，算撤销。
TEST_F(ClientTest, ResumesTransactionThatWasNeverSent) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.send = FakeNode::Send::Swallow;
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return sends() == 1; }));
    client->stop();
    finish(done);
    a.send = FakeNode::Send::Normal;
    make();
    done = spawn(c().resume(report()));
    const int enough = a.requests + 20;
    ASSERT_TRUE(run_until([&] { return a.requests > enough; }));
    EXPECT_FALSE(*done);
    chain.mine(61);
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Canceled);
    EXPECT_EQ(sends(), 1);
}

// 授权在途时重启：查清授权，但不接着兑换。
TEST_F(ClientTest, ResumedApprovalDoesNotTrade) {
    chain.min_tip = 1'000;
    auto done = spawn(c().execute(order(Side::Buy), report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    client->stop();
    finish(done);
    got.clear();
    chain.min_tip = 0;
    make();
    finish(spawn(c().resume(report())));
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Canceled);
    EXPECT_GT(r.fee, 0);
    EXPECT_EQ(run(c().wallet()).position, 20'000);
}

TEST_F(ClientTest, CancelWorksOnlyBeforeSigning) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    const OrderRequest o = order(Side::Buy);
    EXPECT_FALSE(c().cancel(o.cl_id));
    bool answer = false;
    a.before = [&](const std::string& method) {
        if (method == "eth_estimateGas")
            answer = client->cancel(o.cl_id);
    };
    execute(o);
    EXPECT_TRUE(answer);
    EXPECT_EQ(result().status, OrderStatus::Canceled);
    EXPECT_EQ(sends(), 0);

    a.before = nullptr;
    chain.min_tip = 1'000;
    const OrderRequest late = order(Side::Buy);
    auto done = spawn(c().execute(late, report()));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));
    EXPECT_FALSE(c().cancel(late.cl_id)); // 撤不回来了
    chain.min_tip = 0;
    finish(done);
    EXPECT_EQ(result().status, OrderStatus::Filled);
}

// 回执和订单对不上（没有兑换，或者数量不对）：不编一个成交出来。
TEST_F(ClientTest, MismatchedReceiptIsNotReported) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    bool drop_logs = true;
    a.before = [&](const std::string&) {
        for (auto& [hash, receipt] : chain.receipts) {
            if (drop_logs) {
                receipt["logs"] = json::array();
            } else if (!receipt["logs"].empty()) {
                std::string data = receipt["logs"][0]["data"];
                data[65] = data[65] == '1' ? '2' : '1'; // 基础币数量的最后一位
                receipt["logs"][0]["data"] = data;
            }
        }
    };
    for (bool drop : {true, false}) {
        drop_logs = drop;
        const OrderRequest o = order(Side::Buy);
        execute(o);
        ASSERT_EQ(got.size(), 1U); // 只有 New
        EXPECT_EQ(std::get<core::Exec>(got[0]).report.status, OrderStatus::New);
        EXPECT_FALSE(c().lookup(o));
        got.clear();
    }
}

// nonce 已经往前走了，回执却晚一点才查得到：等一等，不能急着说「没有这张单」。
TEST_F(ClientTest, LateReceiptIsStillAFill) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    a.hide_receipts = true;
    int polls = 0;
    a.before = [&](const std::string& method) {
        if (method == "eth_getTransactionReceipt" && chain.wallet(me).nonce > 7 && ++polls == 10)
            a.hide_receipts = false;
    };
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Filled);
    EXPECT_GE(polls, 10);
}

// 流水写不进去，就绝不能发。
TEST_F(ClientTest, NothingIsSentWhenJournalCannotBeWritten) {
    chain.wallet(me).allowance[kUsdc] = 1'000'000'000;
    c();
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit old{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old), 0);
    const rlimit tiny{.rlim_cur = 20, .rlim_max = old.rlim_max};
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &tiny), 0);
    execute(order(Side::Buy));
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &old), 0);
    std::clearerr(stderr); // 标准错误要是也写进文件，刚才一样写不进去，会一直记着出过错
    EXPECT_EQ(result().status, OrderStatus::Rejected);
    EXPECT_EQ(sends(), 0);
    execute(order(Side::Buy)); // 磁盘好了就能接着用
    EXPECT_EQ(result().status, OrderStatus::Filled);
}

TEST_F(ClientTest, FlattenSellsEverythingWithinTheBand) {
    chain.wallet(me).weth += 12'345; // 不到一个最小单位的零头留着
    const Wallet before = run(c().wallet());
    EXPECT_TRUE(run(c().flatten(1'000'000, 77, report()))); // 1%
    const core::ExecReport r = result();
    EXPECT_EQ(r.status, OrderStatus::Filled);
    EXPECT_EQ(r.fill_qty, before.position);
    EXPECT_GE(r.fill_price, before.price * 99 / 100);
    const Wallet after = run(c().wallet());
    EXPECT_EQ(after.position, 0);
    EXPECT_FALSE(run(c().flatten(1'000'000, 78, report())));
    EXPECT_TRUE(got.empty());
    EXPECT_THROW(run(c().flatten(0, 79, report())), std::invalid_argument);
}

// 紧急平仓不等别人的交易：抢同一个 nonce，谁先上链算谁的。
TEST_F(ClientTest, FlattenCompetesWithTransactionInFlight) {
    chain.wallet(me).allowance[kUsdc] = chain.wallet(me).allowance[kWeth] = Int(1) << 70;
    chain.min_tip = 3; // trader 那笔的优先费不够，卡着
    config.max_bumps = 0;
    Client& trader = make();
    std::vector<core::Msg> theirs;
    auto stuck =
        spawn(trader.execute(order(Side::Buy), [&](const core::Msg& m) { theirs.push_back(m); }));
    ASSERT_TRUE(run_until([&] { return !chain.mempool.empty(); }));

    Config guard_config = config;
    guard_config.journal_dir = (dir / "guard").string();
    fs::create_directories(guard_config.journal_dir);
    guard_config.max_bumps = 5;
    Client guard(io, tls, guard_config, 9);
    EXPECT_TRUE(run(guard.flatten(1'000'000, 77, report())));
    EXPECT_EQ(result().status, OrderStatus::Filled);
    finish(stuck);
    ASSERT_FALSE(theirs.empty());
    EXPECT_TRUE(std::holds_alternative<core::NotFound>(theirs.back()));
    EXPECT_EQ(chain.wallet(me).nonce, 8U);
    EXPECT_EQ(chain.wallet(me).weth, 0);
}

// 节点给了大得离谱的数：算它答错了，不能把进程弄崩。
TEST_F(ClientTest, AbsurdBalancesAreNodeErrors) {
    chain.wallet(me).usdc = Int(1) << 200;
    EXPECT_THROW(run(c().wallet()), NodeError);
    execute(order(Side::Buy));
    EXPECT_EQ(result().status, OrderStatus::Rejected);
}

TEST_F(ClientTest, SetupChecksTheChain) {
    finish(spawn(c().check_setup()));
    const auto fails = [&](const std::string& text) {
        std::string what;
        asio::co_spawn(io, make().check_setup(), [&](std::exception_ptr e) {
            try {
                if (e)
                    std::rethrow_exception(e);
                what = "没有报错";
            } catch (const std::exception& x) {
                what = x.what();
            }
        });
        EXPECT_TRUE(run_until([&] { return !what.empty(); }));
        EXPECT_NE(what.find(text), std::string::npos) << what;
        EXPECT_EQ(what.find("secret"), std::string::npos) << what;
    };
    const Config good = config;
    config.chain_id = 1;
    fails("链号");
    config = good;
    config.market.instruments[0].taker_fee = 300'000;
    fails("费率");
    config = good;
    config.market.instruments[0].pool.quote_decimals = 8;
    config.market.instruments[0].pool.base_decimals = 18;
    fails("计价币的小数位");
    config = good;
    config.router = config.quote;
    fails("没有合约");
    config = good;
    std::swap(config.base, config.quote);
    fails("token0");
    config = good;
    a.down = true;
    fails("没有一个节点能用");
}

// 日志和流水里都不能有私钥和节点的密钥。
TEST_F(ClientTest, SecretsStayOutOfLogsAndFiles) {
    a.send_error = "bad request to /secret-path-key";
    testing::internal::CaptureStderr();
    auto done = spawn(c().execute(order(Side::Buy), report()));
    const bool sent = run_until([&] { return sends() >= 2; });
    a.send_error.clear();
    const bool finished = run_until([&] { return *done; });
    const std::string log = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(sent && finished);
    EXPECT_NE(log.find("***"), std::string::npos) << log;
    EXPECT_EQ(log.find("secret-path-key"), std::string::npos) << log;
    EXPECT_EQ(log.find(kKey.substr(2)), std::string::npos);
    for (const auto& f : fs::directory_iterator(dir)) {
        std::ifstream in(f.path());
        const std::string text{std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>()};
        EXPECT_FALSE(text.empty());
        EXPECT_EQ(text.find(kKey.substr(2)), std::string::npos);
        EXPECT_EQ(text.find("secret-path-key"), std::string::npos);
    }
}

TEST_F(ClientTest, RunSyncReturnsAndThrows) {
    // 同步用法：假服务也在这个 io 上跑，所以能走完
    EXPECT_EQ(run_sync(io, c().wallet()).position, 20'000);
    a.down = true;
    EXPECT_THROW(run_sync(io, c().wallet()), NodeError);
}

// 限频时行情让着下单：行情那边在等名额，下单这边照样能发。
TEST_F(ClientTest, OrdersGoAheadOfMarketDataWhenRateLimited) {
    config.calls_per_second = 100;
    auto shared = std::make_shared<Shared>(config.nodes, config.calls_per_second);
    Rpc market(io, tls, shared, 5'000, 40), orders(io, tls, shared, 5'000);
    std::vector<std::string> finished;
    const auto post = [&](Rpc& rpc, int calls, const std::string& name) {
        asio::co_spawn(io, rpc.post(R"([{"id":1,"method":"eth_chainId","params":[]}])", calls),
                       [&finished, name](std::exception_ptr e, const std::string&) {
                           EXPECT_FALSE(e);
                           finished.push_back(name);
                       });
    };
    post(market, 50, "market 1");
    ASSERT_TRUE(run_until([&] { return finished.size() == 1; }));
    post(market, 50, "market 2"); // 桶里还有 50 左右，留 40 就不够了
    post(orders, 40, "order");
    ASSERT_TRUE(run_until([&] { return finished.size() == 3; }));
    EXPECT_EQ(finished, (std::vector<std::string>{"market 1", "order", "market 2"}));
    EXPECT_EQ(shared->stats.rate_limited.load(), 1U);
    EXPECT_EQ(shared->stats.rate_wait.count(), 1U);
}

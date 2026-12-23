#include "quant/venues/uniswap_v3/client.hpp"

#include <algorithm>
#include <stdexcept>
#include <vector>

#include <openssl/crypto.h>

#include "eth.hpp"
#include "journal.hpp"
#include "quant/core/clock.hpp"
#include "quant/evm/abi.hpp"
#include "quant/evm/sign.hpp"
#include "quant/evm/tx.hpp"
#include "quant/risk/wallet.hpp"
#include "rpc.hpp"

namespace quant::venues::uniswap_v3 {

using core::Instrument;
using core::Money;
using core::OrderRequest;
using core::OrderStatus;
using core::RejectReason;
using core::Side;

namespace {

const Instrument& only_instrument(const Config& c) {
    if (c.market.instruments.size() != 1)
        throw std::invalid_argument("这个网关只支持一个池子，要正好给一个品种");
    return c.market.instruments.front();
}

std::uint32_t fee_ppm(const Instrument& i) {
    return static_cast<std::uint32_t>(i.taker_fee / 100);
}

// 节点明确拒绝、而且说明这笔交易不可能在它那里排着队。别的报错（超时、内部错误）都算不知道。
// 「nonce 太低」不在里面：nonce 是刚从链上读的，这时说它太低，最可能是我们自己这笔已经上链了
// （服务商内部重试了一次，把第二次的报错给了我们）。交给 track 按哈希去查。
bool refused(const std::string& error) {
    for (const char* text : {"insufficient funds", "less than block base fee", "intrinsic gas"})
        if (error.find(text) != std::string::npos)
            return true;
    return false;
}

} // namespace

void wipe(Config& config) {
    for (Account& a : config.accounts)
        OPENSSL_cleanse(a.private_key.data(), a.private_key.size());
    config.accounts.clear();
}

asio::awaitable<void> check_setup(Rpc& rpc, const Config& c) {
    const Instrument& i = only_instrument(c);
    const Address pool = Address::parse(c.pool), router = Address::parse(c.router),
                  base = Address::parse(c.base), quote = Address::parse(c.quote);
    auto get = [](std::uint64_t id, const Address& to, std::string_view signature) {
        return eth_call(id, to, evm::encode_call(signature, {}));
    };
    const std::vector<Call> calls{
        {1, "eth_chainId", "[]"},
        get(2, pool, "token0()"),
        get(3, pool, "token1()"),
        get(4, pool, "fee()"),
        get(5, pool, "factory()"),
        get(6, router, "factory()"),
        get(7, base, "decimals()"),
        get(8, quote, "decimals()"),
        {9, "eth_getCode", "[\"" + evm::to_hex(router.bytes) + "\",\"latest\"]"},
    };
    std::size_t good = 0;
    std::string why;
    for (std::size_t n = 0; n < rpc.size(); ++n) {
        const net::HttpResponse r =
            co_await rpc.post_once(batch(calls), static_cast<int>(calls.size()));
        try {
            if (r.outcome != net::Outcome::Ok || r.status != 200)
                throw NodeError(r.outcome == net::Outcome::Ok ? "HTTP " + std::to_string(r.status)
                                                              : r.error);
            const Replies x(r.body);
            auto expect = [](bool ok, const char* what) {
                if (!ok)
                    throw SetupError(std::string("配置和链上的对不上：") + what);
            };
            auto address = [&](std::uint64_t id) {
                return Address::from_word(one_word(x.at(id), "(address)"));
            };
            auto number = [&](std::uint64_t id, const char* type) {
                return one_word(x.at(id), type).to_u64();
            };
            expect(hex_u64(x.at(1)) == c.chain_id, "链号");
            expect(!hex_bytes(x.at(9)).empty(), "路由地址上没有合约");
            expect(address(2) == base, "池子的 token0");
            expect(address(3) == quote, "池子的 token1");
            expect(number(4, "(uint24)") == fee_ppm(i), "池子的费率");
            // 路由按自己的工厂算池子的地址，不看我们配的是哪个。工厂相同，换的才是这个池子
            expect(address(5) == address(6), "池子和路由不是同一个工厂的");
            expect(number(7, "(uint8)") == static_cast<unsigned>(i.pool.base_decimals),
                   "基础币的小数位");
            expect(number(8, "(uint8)") == static_cast<unsigned>(i.pool.quote_decimals),
                   "计价币的小数位");
            ++good;
        } catch (const SetupError&) {
            throw;
        } catch (...) {
            try {
                rethrow_as_node_error();
            } catch (const NodeError& e) {
                why = e.what();
                rpc.log("节点 " + std::to_string(rpc.node()) + " 核对不了：" + why);
            }
        }
        rpc.next_node(); // 转一圈正好回到主节点
    }
    if (good == 0)
        throw NodeError("没有一个节点能用：" + why);
}

struct Client::Impl {
    Config config;
    Instrument instrument;
    std::uint32_t account_id;
    evm::PrivateKey key;
    Address router, base, quote, pool;
    Journal journal;
    Rpc rpc;

    struct Working {
        OrderRequest order;
        bool signed_ = false; // 有一笔兑换已经签了名，撤不回来了
        bool acked = false;
        bool cancel = false;
        std::int64_t received_ns = 0; // 单调时钟
    };
    std::optional<Working> working;
    // 成交之后马上去问，碰上慢一拍的机器，会读到成交之前的余额和 nonce。重启之后从流水里接上。
    Floor floor;

    // 落后的节点说的「没有」不可信。时间只和本机的钟比，不和别的节点说过的比：
    // 那样一个节点说错一次，后面正常的就全被当成落后了。
    void check_head(const Header& h) const {
        const std::int64_t now = core::utc_now_ns();
        check_not_ahead(h, now);
        if (h.number < floor.block)
            throw NodeError("节点落后了，还没看见我们最近的一笔交易");
        // 截止时间是按链头的时间算的，链头太旧，发出去就已经过期了，白花 gas
        if (now / 1'000'000'000 - h.time_s > config.max_head_lag_s)
            throw NodeError("链头太旧：节点落后，或者链停了");
    }

    static const std::string& key_of(const Config& c, std::uint32_t account_id) {
        for (const Account& a : c.accounts)
            if (a.account_id == account_id)
                return a.private_key;
        throw std::invalid_argument("没有配置账户 " + std::to_string(account_id));
    }

    Impl(asio::io_context& io, asio::ssl::context& tls, const Config& c, std::uint32_t id,
         std::shared_ptr<Shared> shared)
        : config(c), instrument(only_instrument(c)), account_id(id),
          key(evm::PrivateKey::from_hex(key_of(c, id))), router(Address::parse(c.router)),
          base(Address::parse(c.base)), quote(Address::parse(c.quote)),
          pool(Address::parse(c.pool)),
          journal(c.journal_dir + "/uniswap_v3-" + std::to_string(c.chain_id) + "-" +
                  evm::to_hex(key.address().bytes) + ".jsonl"),
          rpc(io, tls,
              shared ? std::move(shared) : std::make_shared<Shared>(c.nodes, c.calls_per_second),
              c.request_timeout_ms),
          floor(journal.floor()) {
        wipe(config); // 私钥只留在 key 里
        core::validate(instrument);
    }

    // ---- 读链上的状态 ----

    struct State {
        Header head;
        std::uint64_t nonce{}, pending_nonce{};
        Int eth, base, quote, allowance;
        Slot0 slot0;
        Int liquidity;
        std::int64_t price{};
        Wallet wallet;
    };

    State parse_state(const std::string& body) {
        const Replies r(body);
        auto word = [&](std::uint64_t id, const char* type) {
            return to_int(one_word(r.at(id), type));
        };
        State s{.head = parse_header(r.at(1)),
                .nonce = hex_u64(r.at(2)),
                .pending_nonce = hex_u64(r.at(3)),
                .eth = to_int(hex_word(r.at(4))),
                .base = word(5, "(uint256)"),
                .quote = word(6, "(uint256)"),
                .allowance = word(7, "(uint256)"),
                .slot0 = parse_slot0(r.at(8)),
                .liquidity = word(9, "(uint128)")};
        s.price = price_fixed(s.slot0.sqrt_price, instrument);
        s.wallet = wallet_of(s); // 大得离谱的余额在这里就溢出报错，算节点的错
        check_head(s.head);
        if (s.nonce < floor.nonce)
            throw NodeError("节点还没跟上我们最近的一笔交易");
        return s;
    }

    // 换着节点试几次。allowance_of 是要看哪个代币的授权。
    asio::awaitable<State> read_state(Address allowance_of) {
        const evm::Address me = key.address();
        const std::string mine = "[\"" + evm::to_hex(me.bytes) + "\",";
        const Bytes balance = evm::encode_call("balanceOf(address)", {me.word()});
        const std::vector<Call> calls{
            get_block(1, {}),
            {2, "eth_getTransactionCount", mine + "\"latest\"]"},
            {3, "eth_getTransactionCount", mine + "\"pending\"]"},
            {4, "eth_getBalance", mine + "\"latest\"]"},
            eth_call(5, base, balance),
            eth_call(6, quote, balance),
            eth_call(7, allowance_of,
                     evm::encode_call("allowance(address,address)", {me.word(), router.word()})),
            eth_call(8, pool, evm::encode_call("slot0()", {})),
            eth_call(9, pool, evm::encode_call("liquidity()", {})),
        };
        std::string why;
        for (std::size_t tries = 0; tries < 2 * rpc.size() + 2; ++tries) {
            const std::string body =
                co_await rpc.post(batch(calls), static_cast<int>(calls.size()));
            try {
                try {
                    co_return parse_state(body);
                } catch (...) {
                    rethrow_as_node_error();
                }
            } catch (const NodeError& e) {
                why = e.what();
            }
            rpc.next_node();
            co_await sleep_for(config.receipt_poll_ms);
        }
        throw NodeError(why);
    }

    std::int64_t position_of(const State& s) const {
        return to_i64(Int(s.base / ten_to(instrument.pool.base_decimals - instrument.qty_exp)));
    }
    Money cash_of(const State& s) const {
        return to_i64(Int(s.quote * ten_to(core::kMoneyExp - instrument.pool.quote_decimals)));
    }

    Wallet wallet_of(const State& s) const {
        Wallet w{.block = s.head.number,
                 .time_s = s.head.time_s,
                 .price = s.price,
                 .position = position_of(s),
                 .cash = cash_of(s),
                 .gas_balance = gas_cost(instrument, s.eth, s.price)};
        w.equity =
            w.cash + core::notional(w.price, instrument.price_exp, w.position, instrument.qty_exp);
        return w;
    }

    // ---- 回报 ----

    core::Exec exec(const OrderRequest& o, OrderStatus status,
                    RejectReason reason = RejectReason::None, Money fee = 0) const {
        const std::int64_t now = core::utc_now_ns();
        core::Exec e{.recv_ts = now, .account_id = account_id, .reserved = 0, .report = {}};
        e.report.ts_ns = now;
        e.report.cl_id = o.cl_id;
        e.report.instrument_id = o.instrument_id;
        e.report.status = status;
        e.report.reason = reason;
        e.report.side = o.side;
        e.report.fee = fee;
        return e;
    }
    core::NotFound not_found(const OrderRequest& o) const {
        return {.recv_ts = core::utc_now_ns(),
                .cl_id = o.cl_id,
                .account_id = account_id,
                .instrument_id = o.instrument_id};
    }

    // 先报再记。反过来的话，磁盘满了会把已经成交的回报吞掉；
    // 报完没记上就死了，重启后会再查出一次同样的结果，而那时核心已经从快照重新开始了。
    void finish(const core::Msg& msg, Journal::End how, const Report& report) {
        const std::uint64_t cl_id = working->order.cl_id;
        working.reset();
        report(msg);
        end(cl_id, how);
    }
    void end(std::uint64_t cl_id, Journal::End how) {
        if (!journal.known(cl_id))
            return;
        try {
            journal.end(cl_id, how, floor);
        } catch (const JournalError& e) { // 之后的单都会被拒，见 execute
            rpc.log(e.what());
        }
    }
    void reject(RejectReason reason, const std::string& why, Money carried, const Report& report) {
        const OrderRequest o = working->order;
        rpc.log("单 " + std::to_string(o.cl_id) + " 没有发出去：" + why);
        // 授权那笔已经让我们报过 New 了：报过 New 的单不能再说被拒（核心的状态机不收），算撤销
        if (working->acked)
            return cancel_now(carried, report);
        finish(exec(o, OrderStatus::Rejected, reason, carried), Journal::End::Rejected, report);
    }

    void acked(const Report& report) {
        if (!working->acked) {
            working->acked = true;
            report(exec(working->order, OrderStatus::New));
        }
    }

    // ---- 发交易 ----

    struct Refused {
        RejectReason reason{};
        std::string why;
        bool moved = false; // 价格跑出了保护价，单子本身没有错
    };
    void refuse(const Refused& r, Money carried, const Report& report) {
        if (!r.moved)
            return reject(r.reason, r.why, carried, report);
        // 和上链后回滚一样算撤销：核心隔一会儿再试。报成被拒，它会马上重试，
        // 行情快的时候连着 10 次就只许减仓了
        rpc.log("单 " + std::to_string(working->order.cl_id) + " 没有发出去：" + r.why);
        cancel_now(carried, report);
    }

    evm::SignedTx sign(const Pending& p, std::uint64_t max_fee, std::uint64_t tip) const {
        return evm::sign({.chain_id = config.chain_id,
                          .nonce = p.nonce,
                          .max_priority_fee = U256::of(tip),
                          .max_fee = U256::of(max_fee),
                          .gas_limit = p.gas_limit,
                          .to = p.to,
                          .value = {},
                          .data = p.data},
                         key);
    }

    // 模拟一遍，定好 gas 和报价。返回不能发的原因，空就是可以发。
    asio::awaitable<std::optional<Refused>> prepare(Pending& p) {
        const std::string tx = R"({"from":")" + evm::to_hex(key.address().bytes) + R"(","to":")" +
                               evm::to_hex(p.to.bytes) + R"(","data":")" + evm::to_hex(p.data) +
                               "\"}";
        const std::vector<Call> calls{{1, "eth_call", "[" + tx + ",\"latest\"]"},
                                      {2, "eth_estimateGas", "[" + tx + "]"},
                                      get_block(3, {})};
        std::uint64_t gas = 0;
        std::string why;
        for (std::size_t tries = 0; gas == 0 && tries < 2 * rpc.size(); ++tries) {
            const std::string body = co_await rpc.post(batch(calls), 3);
            try {
                try {
                    const Replies r(body);
                    check_head(parse_header(r.at(3))); // 落后的节点还不知道刚上链的授权
                    for (std::uint64_t id : {1, 2})
                        if (const Reply* x = r.find(id);
                            x && x->error.find("revert") != std::string::npos)
                            co_return Refused{
                                RejectReason::None, "模拟执行失败，" + x->error,
                                x->error.find("Too much requested") != std::string::npos ||
                                    x->error.find("Too little received") != std::string::npos};
                    hex_bytes(r.at(1));
                    gas = hex_u64(r.at(2));
                } catch (...) {
                    rethrow_as_node_error();
                }
            } catch (const NodeError& e) {
                why = e.what();
                rpc.next_node();
            }
        }
        if (gas == 0)
            throw NodeError(why);
        if (gas > config.max_gas_units / 3 * 2)
            co_return Refused{RejectReason::None, "要用的 gas 超过上限"};
        p.gas_limit = gas + gas / 2; // 估算到上链之间池子可能变，多留一半
        co_return std::nullopt;
    }

    // 给 p 加一个报价，过钱包的检查。
    std::optional<Refused> quote_fee(const Pending& p, const State& s, Attempt& a) const {
        // 实际按当时的 base fee 收，这里只是上限，翻一倍留余量。受单笔 gas 费的上限约束
        const auto base_fee = static_cast<std::uint64_t>(s.head.base_fee);
        const std::uint64_t cap = config.max_gas_fee_wei / p.gas_limit;
        a.max_fee = std::min(base_fee * 2, cap);
        a.tip = 1;
        // 过期的那笔还占着这个 nonce：节点要是还留着它，得比它出价高才肯换。
        // 但加到上限、加到付得起为止，不能再多：它多半早就被节点丢了，不能为了一笔死掉的交易
        // 把钱包锁住。真还在、又没压过它，节点会说不收，这张单等到过期就是。
        if (const auto& old = journal.expired(); old && old->nonce == p.nonce) {
            const Int most = std::min(Int(std::min(raised(old->attempts.back().max_fee), cap)),
                                      Int(s.eth / p.gas_limit));
            a.max_fee = std::max(a.max_fee, static_cast<std::uint64_t>(most));
            a.tip = old->attempts.back().tip + 1;
        }
        if (a.max_fee < base_fee || a.max_fee < a.tip)
            return Refused{RejectReason::None,
                           risk::to_string(risk::WalletVerdict::GasTooExpensive)};
        return check_fee(p, s.eth, a.max_fee);
    }
    static std::uint64_t raised(std::uint64_t fee) { return fee + fee / 4 + 1; }

    std::optional<Refused> check_fee(const Pending& p, const Int& eth,
                                     std::uint64_t max_fee) const {
        const Int most = (Int(1) << 128) - 1;
        const auto verdict =
            risk::check_gas(config.max_gas_fee_wei, static_cast<risk::Wei>(eth < most ? eth : most),
                            {.gas_limit = p.gas_limit, .max_fee_per_gas = max_fee, .value = 0});
        if (verdict == risk::WalletVerdict::Ok)
            return std::nullopt;
        return Refused{verdict == risk::WalletVerdict::InsufficientGas
                           ? RejectReason::InsufficientFunds
                           : RejectReason::None,
                       risk::to_string(verdict)};
    }

    enum class Sent : std::uint8_t { Accepted, Refused, Unknown };

    // 把已经签好的交易发给节点。同一份字节发多少遍都只会上链一次，所以一个节点没说清楚就接着发给下一个。
    asio::awaitable<Sent> broadcast(const Bytes& raw, const U256& hash) {
        const std::vector<Call> calls{
            {1, "eth_sendRawTransaction", "[\"" + evm::to_hex(raw) + "\"]"}};
        bool maybe = false; // 有节点可能已经收下了
        for (std::size_t n = 0; n < rpc.size(); ++n) {
            const net::HttpResponse r = co_await rpc.post_once(batch(calls), 1);
            if (r.outcome == net::Outcome::Ok && r.status == 200) {
                try {
                    const Replies x(r.body);
                    const Reply* reply = x.find(1);
                    if (reply && reply->ok() && hex_word(reply->result) == hash)
                        co_return Sent::Accepted;
                    if (reply && reply->error.find("already known") != std::string::npos)
                        co_return Sent::Accepted;
                    if (reply && refused(reply->error) && !maybe) {
                        rpc.log("节点拒绝了交易：" + reply->error);
                        co_return Sent::Refused;
                    }
                    if (reply && !reply->ok())
                        rpc.log("发交易没有得到明确的结果：" + reply->error);
                } catch (const std::exception& e) { // 响应看不懂，也是不知道
                    rpc.log(std::string("发交易的响应看不懂：") + e.what());
                }
                maybe = true;
            } else if (r.outcome != net::Outcome::NotSent) {
                maybe = true; // 超时、断开、5xx
            }
            rpc.next_node();
        }
        co_return maybe ? Sent::Unknown : Sent::Refused;
    }

    struct Outcome {
        enum class Kind : std::uint8_t {
            Mined,   // 上链了，成功或者回滚看回执
            Dropped, // 上一笔过期的先上了链，占掉了 nonce。这一笔作废，receipt 是那一笔的
            Expired, // 过了截止时间还没上链
            Gone,    // nonce 被我们不认识的交易占了
        } kind{};
        Receipt receipt;
        Money gas{};                // 花掉的 gas 费
        std::optional<Fill> fill{}; // 兑换成功了，而且回执和订单对得上
    };

    // 一次查询的结果。
    struct Look {
        std::optional<Outcome> outcome; // 有回执了
        Header head;
        std::uint64_t nonce{};
    };
    Look parse_look(const std::string& body, const std::vector<Call>& calls, const Pending& p) {
        const Replies r(body);
        Look k{.outcome = {}, .head = parse_header(r.at(1)), .nonce = hex_u64(r.at(2))};
        for (const Call& c : calls) {
            if (c.method != "eth_getTransactionReceipt")
                continue;
            const Json v = r.at(c.id); // 少了这一条是节点没答全，不能当成「还没有回执」
            if (!v.is_null())
                k.outcome = read_receipt(v, k.head, p);
        }
        // 有回执是实打实的证据，谁给的都算；「没有」才要看这个节点是不是落后
        if (!k.outcome)
            check_head(k.head);
        return k;
    }

    // 金额在这里就换算好：数值离谱的算节点答错，换一个再问，不让它走到报成交那一步。
    Outcome read_receipt(Json v, const Header& head, const Pending& p) const {
        Outcome o{.kind = Outcome::Kind::Mined, .receipt = parse_receipt(v, pool, key.address())};
        const auto& old = journal.expired();
        auto same = [&](const Attempt& a) { return a.hash == o.receipt.hash; };
        const Pending* of = &p;
        auto a = std::ranges::find_if(p.attempts, same);
        if (a == p.attempts.end()) {
            if (!old || (a = std::ranges::find_if(old->attempts, same)) == old->attempts.end())
                throw NodeError("节点给了别的交易的回执");
            o.kind = Outcome::Kind::Dropped;
            of = &*old;
        }
        // 正好在两个回答之间上链也会这样，再问一次就好
        if (o.receipt.block > head.number)
            throw NodeError("回执里的块比链头还新");
        if (o.receipt.gas_wei > Int(of->gas_limit) * a->max_fee)
            throw NodeError("回执里的 gas 费比我们签的上限还高");
        o.gas = gas_cost(instrument, o.receipt.gas_wei, p.pool_price);
        if (o.kind == Outcome::Kind::Mined && o.receipt.success && !p.approve)
            o.fill = fill_of(p.order, o.receipt);
        return o;
    }

    // 回执里的兑换和订单对不上，返回空。
    std::optional<Fill> fill_of(const OrderRequest& order, const Receipt& receipt) const {
        if (receipt.swaps.size() != 1)
            return std::nullopt;
        const SwapEvent& s = receipt.swaps.front();
        const bool buy = order.side == Side::Buy;
        // 池子收进为正：买入时基础币是付出，计价币是收进
        const __int128 out = buy ? s.amount0 : s.amount1, in = buy ? s.amount1 : s.amount0;
        const auto paid = static_cast<unsigned __int128>(in);
        const auto got = -static_cast<unsigned __int128>(out);
        if (out >= 0 || in <= 0 || Int(buy ? got : paid) != base_units(instrument, order.qty))
            return std::nullopt;
        return settle(instrument, order.side, order.qty, Int(buy ? paid : got));
    }

    // 查到有结果为止。resend：卡住了要不要重发、提价。节点断了就一直等。
    asio::awaitable<Outcome> track(Pending& p, bool resend, const Report& report) {
        // 每个节点都问过好几遍还是同样的说法，才下「上不了链」的结论。默认的间隔下至少 5 秒：
        // 回执可能比 nonce 晚一点查得到，下早了就把一笔成交说成了没有
        const int sure = std::max(20, static_cast<int>(3 * rpc.size()));
        int gone = 0, late = 0;
        std::int64_t priced = core::mono_now_ns(), last_send = priced;
        for (;;) {
            co_await sleep_for(config.receipt_poll_ms);
            // 区块要排在 nonce 前面：「这个块的时间过了截止时间，之后 nonce 还空着」才说明上不了链
            std::vector<Call> calls{get_block(1, {}),
                                    {2, "eth_getTransactionCount",
                                     "[\"" + evm::to_hex(key.address().bytes) + "\",\"latest\"]"}};
            auto ask = [&](const std::vector<Attempt>& attempts) {
                for (const Attempt& a : attempts)
                    calls.push_back({calls.size() + 10, "eth_getTransactionReceipt",
                                     "[\"" + a.hash.hex() + "\"]"});
            };
            ask(p.attempts);
            if (const auto& old = journal.expired(); old && old->nonce == p.nonce)
                ask(old->attempts);
            std::optional<Look> look;
            try {
                const std::string body =
                    co_await rpc.post(batch(calls), static_cast<int>(calls.size()));
                try {
                    look = parse_look(body, calls, p);
                } catch (...) {
                    rethrow_as_node_error();
                }
            } catch (const NodeError& e) {
                rpc.log(std::string("查在途的交易：") + e.what());
            }
            if (!look) {
                rpc.next_node();
                continue;
            }
            if (look->outcome) {
                floor.block = std::max(floor.block, look->outcome->receipt.block);
                floor.nonce = std::max(floor.nonce, p.nonce + 1);
                co_return *look->outcome;
            }
            if (look->nonce > p.nonce) {
                // 也可能只是回执还没建好索引
                if (++gone >= sure) {
                    floor.nonce = std::max(floor.nonce, p.nonce + 1);
                    co_return Outcome{.kind = Outcome::Kind::Gone, .receipt = {}};
                }
                rpc.next_node();
                continue;
            }
            gone = 0;
            // 链上的钟和本机的钟都过了才算。只凭节点说的，它快几秒就会把还能成交的说成过期
            if (std::min(look->head.time_s, core::utc_now_ns() / 1'000'000'000) >
                static_cast<std::int64_t>(p.deadline_s)) {
                if (++late >= sure)
                    co_return Outcome{.kind = Outcome::Kind::Expired, .receipt = {}};
                rpc.next_node();
                continue;
            }
            late = 0;
            const std::int64_t now = core::mono_now_ns(),
                               stuck_ns = config.resend_after_ms * 1'000'000;
            if (!resend)
                continue;
            const Attempt& last = p.attempts.back();
            if (now - priced >= stuck_ns &&
                p.attempts.size() <= static_cast<std::size_t>(config.max_bumps)) {
                priced = now;
                const Attempt next{
                    .hash = {},
                    .max_fee = std::max(raised(last.max_fee),
                                        static_cast<std::uint64_t>(look->head.base_fee) * 2),
                    .tip = last.tip + 1};
                // 余额在签第一笔之前查过，这里只看单笔费用的上限。超了就不再提价，接着等
                if (static_cast<risk::Wei>(next.max_fee) * p.gas_limit <= config.max_gas_fee_wei) {
                    rpc.log("交易卡住了，提价重发，nonce " + std::to_string(p.nonce));
                    try {
                        if (co_await send(p, next) == Sent::Accepted)
                            acked(report);
                    } catch (const JournalError& e) { // 没记下来就不提价，原来那笔接着等
                        rpc.log(e.what());
                    }
                    last_send = core::mono_now_ns();
                    continue;
                }
            }
            // 没人确认收到过，就每秒再发一遍；收到过的，隔久一点再提醒一次
            if (now - last_send >=
                (working->acked ? stuck_ns : std::min<std::int64_t>(stuck_ns, 1'000'000'000))) {
                const evm::SignedTx tx = sign(p, last.max_fee, last.tip);
                if (co_await broadcast(tx.raw, tx.hash) == Sent::Accepted)
                    acked(report);
                last_send = core::mono_now_ns();
            }
        }
    }

    // 签名、落盘、发出去。
    asio::awaitable<Sent> send(Pending& p, Attempt a) {
        const std::int64_t begin = core::mono_now_ns();
        const evm::SignedTx tx = sign(p, a.max_fee, a.tip);
        a.hash = tx.hash;
        p.attempts.push_back(a);
        try {
            journal.sent(p); // 先记再发。记不下来就不发
        } catch (...) {
            p.attempts.pop_back();
            throw;
        }
        const std::int64_t out = core::mono_now_ns();
        if (p.attempts.size() == 1)
            rpc.stats().sign.record(out - (working->received_ns ? working->received_ns : begin));
        const Sent sent = co_await broadcast(tx.raw, tx.hash);
        if (sent == Sent::Accepted)
            rpc.stats().round_trip.record(core::mono_now_ns() - out);
        co_return sent;
    }

    // 从模拟到有结果。返回空：没发出去，已经报了拒单。
    asio::awaitable<std::optional<Outcome>> transact(Pending& p, const State& s,
                                                     const Report& report) {
        auto refuse = [&](const Refused& r) {
            this->refuse(r, p.carried, report);
            return std::nullopt;
        };
        if (const auto no = co_await prepare(p))
            co_return refuse(*no);
        Attempt first;
        if (const auto no = quote_fee(p, s, first))
            co_return refuse(*no);
        if (working->cancel) {
            cancel_now(p.carried, report);
            co_return std::nullopt;
        }
        working->signed_ = !p.approve;
        const Sent sent = co_await send(p, first);
        if (sent == Sent::Refused)
            co_return refuse({RejectReason::None, "节点都没有收下"});
        if (sent == Sent::Accepted)
            acked(report);
        co_return co_await track(p, true, report);
    }

    void cancel_now(Money carried, const Report& report) {
        const OrderRequest o = working->order;
        finish(exec(o, OrderStatus::Canceled, RejectReason::None, carried), Journal::End::Canceled,
               report);
    }

    // 兑换有结果了，或者授权没成，这张单到此为止。
    void conclude(const Pending& p, const Outcome& o, const Report& report) {
        const OrderRequest order = p.order;
        const Money fee = p.carried + o.gas;
        auto canceled = [&](Journal::End how) {
            finish(exec(order, OrderStatus::Canceled, RejectReason::None, fee), how, report);
        };
        switch (o.kind) {
        case Outcome::Kind::Expired:
            return canceled(Journal::End::Expired);
        case Outcome::Kind::Dropped:
            return canceled(Journal::End::Canceled);
        case Outcome::Kind::Gone:
            return finish(not_found(order), Journal::End::NotFound, report);
        case Outcome::Kind::Mined:
            break;
        }
        if (!o.receipt.success || p.approve)
            return canceled(Journal::End::Canceled);

        if (!o.fill) {
            // 合约保证不会这样。真发生了就不能猜一个成交出来：不报，核心会一直查不到，自己降级
            rpc.log("单 " + std::to_string(order.cl_id) + " 的回执和订单对不上，需要人工核对：" +
                    o.receipt.hash.hex());
            working.reset();
            end(order.cl_id, Journal::End::Unclear);
            return;
        }
        core::Exec e = exec(order, OrderStatus::Filled, RejectReason::None, fee + o.fill->pool_fee);
        e.report.fill_price = o.fill->price;
        e.report.fill_qty = order.qty;
        finish(e, Journal::End::Filled, report);
    }

    // ---- 一张单 ----

    std::optional<RejectReason> check_static(const OrderRequest& o) const {
        if (o.instrument_id != instrument.id)
            return RejectReason::UnknownInstrument;
        if (journal.known(o.cl_id))
            return RejectReason::DuplicateId;
        if (o.kind != core::OrderKind::Ioc)
            return RejectReason::PoolHasNoBook;
        if (o.price <= 0 || o.price % instrument.tick != 0)
            return RejectReason::BadPrice;
        if (o.qty <= 0 || o.qty % instrument.lot != 0)
            return RejectReason::BadQty;
        try {
            if (core::notional(o.price, instrument.price_exp, o.qty, instrument.qty_exp) <
                instrument.min_notional)
                return RejectReason::BelowMinNotional;
        } catch (const std::overflow_error&) {
            return RejectReason::BadQty;
        }
        return std::nullopt;
    }

    // 发之前按链上的现状再查一遍。返回不能做的原因。
    std::optional<Refused> check_state(const OrderRequest& o, const State& s, const Int& need,
                                       bool compete) const {
        const bool buy = o.side == Side::Buy;
        const auto& old = journal.expired();
        if (!compete && s.pending_nonce > s.nonce && !(old && old->nonce == s.nonce))
            return Refused{RejectReason::None, "这个地址有别人发的交易在途"};
        if (need > (buy ? s.quote : s.base))
            return Refused{RejectReason::InsufficientFunds, "余额不够"};
        // 平仓的卖单（熔断平仓、紧急平仓）只靠最少收款兜底，由接下来的模拟按真实的池子判断。
        // 冲击上限不能拦它：流动性变差、最该平掉的时候，正好是冲击最大的时候
        if (o.reduce_only && !buy)
            return std::nullopt;
        const Quote q = quote_order(instrument, o, s.slot0.sqrt_price, s.liquidity);
        if (q.too_far)
            return Refused{RejectReason::ImpactTooLarge, "冲击超过上限"};
        const Int limit = limit_units(instrument, o);
        if (buy ? q.quote_units > limit : q.quote_units < limit)
            return Refused{RejectReason::None, "现在的价格已经越过保护价", true};
        if (buy && s.wallet.equity + s.wallet.gas_balance > config.max_funds)
            return Refused{RejectReason::None, "地址里的资金超过上限，只许卖"};
        return std::nullopt;
    }

    // compete：地址上有别人发的交易在途也照发，抢同一个 nonce。只有紧急平仓才这样。
    asio::awaitable<void> execute(OrderRequest o, const Report& report, bool compete = false) {
        if (working)
            throw std::logic_error("上一张单还没做完");
        if (journal.open()) { // 没有先 resume，或者上一张的结果没写进流水
            rpc.log("流水里还有一张没有结果的单，不能下新的");
            report(exec(o, OrderStatus::Rejected));
            co_return;
        }
        if (const auto bad = check_static(o)) {
            report(exec(o, OrderStatus::Rejected, *bad));
            co_return;
        }
        working = Working{.order = o, .received_ns = core::mono_now_ns()};
        const bool buy = o.side == Side::Buy;
        const Address pay = buy ? quote : base;
        const Int need = buy ? limit_units(instrument, o) : base_units(instrument, o.qty);
        Money carried = 0;
        std::string broken;
        for (bool approved = false;; approved = true) {
            try {
                const State s = co_await read_state(pay);
                if (working->cancel) {
                    cancel_now(carried, report);
                    co_return;
                }
                if (const auto no = check_state(o, s, need, compete)) {
                    refuse(*no, carried, report);
                    co_return;
                }
                Pending p{.order = o,
                          .approve = s.allowance < need,
                          .nonce = s.nonce,
                          .to = router,
                          .data = {},
                          .gas_limit = 0,
                          // 节点的钟快几秒，不能让截止时间也跟着往后放
                          .deadline_s = static_cast<std::uint64_t>(
                              std::min(s.head.time_s, core::utc_now_ns() / 1'000'000'000) +
                              config.deadline_s),
                          .pool_price = s.price,
                          .carried = carried,
                          .attempts = {}};
                if (!p.approve) {
                    p.data = swap_data({.side = o.side,
                                        .base = base,
                                        .quote = quote,
                                        .recipient = key.address(),
                                        .fee_ppm = fee_ppm(instrument),
                                        .amount = base_units(instrument, o.qty),
                                        .limit = limit_units(instrument, o),
                                        .deadline_s = p.deadline_s});
                    if (const auto result = co_await transact(p, s, report))
                        conclude(p, *result, report);
                    co_return;
                }
                if (approved) {
                    reject(RejectReason::None, "授权上链了但额度还是不够", carried, report);
                    co_return;
                }
                // 只授权这一单要用的。买入时按最多付出算，用剩的一点留在那里，下次不够再授权
                const U256 amount = to_u256(need);
                const auto verdict = risk::check_approve(
                    router.bytes, buy ? config.max_allowance_quote : config.max_allowance_base,
                    router.bytes, amount.be);
                if (verdict != risk::WalletVerdict::Ok) {
                    reject(RejectReason::None, risk::to_string(verdict), carried, report);
                    co_return;
                }
                p.to = pay;
                p.data = evm::encode_call("approve(address,uint256)", {router.word(), amount});
                const auto result = co_await transact(p, s, report);
                if (!result)
                    co_return;
                if (result->kind != Outcome::Kind::Mined || !result->receipt.success) {
                    conclude(p, *result, report);
                    co_return;
                }
                carried += result->gas;
                journal.approved(o.cl_id, carried, floor);
                continue;
            } catch (const NodeError& e) { // 只会从「读」里冒出来，这时没有交易在途
                broken = e.what();
            } catch (
                const JournalError& e) { // 第一次报价没记下来，也就没有发；提价时的在 track 里接住
                broken = e.what();
            }
            reject(RejectReason::None, broken, carried, report);
            co_return;
        }
    }

    asio::awaitable<void> resume(const Report& report) {
        if (!journal.open())
            co_return;
        Pending p = *journal.open();
        working = Working{.order = p.order, .signed_ = true};
        if (p.attempts.empty()) { // 授权完就退出了，兑换还没发。目标早就变了，不接着做
            cancel_now(p.carried, report);
            co_return;
        }
        rpc.log("接着查上次在途的交易，nonce " + std::to_string(p.nonce));
        // 只查不发：可能是记完还没来得及发就死了，那就等它过截止时间
        const Outcome o = co_await track(p, false, report);
        conclude(p, o, report);
    }
};

// ---- 外壳 ----

Client::Client(asio::io_context& io, asio::ssl::context& tls, const Config& config,
               std::uint32_t account_id, std::shared_ptr<Shared> shared)
    : impl_(std::make_unique<Impl>(io, tls, config, account_id, std::move(shared))) {}
Client::~Client() = default;

std::string Client::address() const {
    return impl_->key.address().str();
}

asio::awaitable<void> Client::check_setup() {
    return uniswap_v3::check_setup(impl_->rpc, impl_->config);
}

asio::awaitable<Wallet> Client::wallet() {
    co_return (co_await impl_->read_state(impl_->quote)).wallet;
}

asio::awaitable<void> Client::resume(Report report) {
    co_await impl_->resume(report);
}

asio::awaitable<void> Client::execute(OrderRequest order, Report report) {
    co_await impl_->execute(order, report);
}

asio::awaitable<bool> Client::flatten(std::int64_t band, std::uint64_t cl_id, Report report) {
    if (band <= 0 || band >= core::kMoneyOne)
        throw std::invalid_argument("保护价的带宽必须在 (0, 1) 内");
    const Wallet w = co_await wallet();
    const Instrument& i = impl_->instrument;
    const std::int64_t all = core::trunc_to_step(w.position, i.lot);
    if (all == 0 || core::notional(w.price, i.price_exp, all, i.qty_exp) < i.min_notional)
        co_return false;
    // 一次最多授权这么多，再多的下一次卖
    const std::uint64_t once =
        std::min(impl_->config.max_allowance_base /
                     static_cast<std::uint64_t>(core::pow10(i.pool.base_decimals - i.qty_exp)),
                 static_cast<std::uint64_t>(all));
    OrderRequest o{.cl_id = cl_id,
                   .instrument_id = i.id,
                   .side = Side::Sell,
                   .kind = core::OrderKind::Ioc,
                   .price = 0,
                   .qty = core::trunc_to_step(static_cast<std::int64_t>(once), i.lot),
                   .reduce_only = true};
    // 整个式子算完再向上取整，绝不低于带宽
    const __int128 exact = static_cast<__int128>(w.price) * (core::kMoneyOne - band);
    o.price = core::ceil_to_step(
        static_cast<std::int64_t>((exact + core::kMoneyOne - 1) / core::kMoneyOne), i.tick);
    co_await impl_->execute(o, report, true);
    co_return true;
}

bool Client::cancel(std::uint64_t cl_id) {
    auto& w = impl_->working;
    if (!w || w->order.cl_id != cl_id || w->signed_)
        return false;
    w->cancel = true;
    return true;
}

std::optional<core::Msg> Client::lookup(const OrderRequest& o) const {
    const Impl& i = *impl_;
    if (i.working && i.working->order.cl_id == o.cl_id)
        return i.working->acked
                   ? std::optional<core::Msg>(i.exec(i.working->order, OrderStatus::New))
                   : std::nullopt;
    if (!i.journal.known(o.cl_id))
        return i.not_found(o); // 签名之前必定先记流水，没记过就一定没发过
    switch (i.journal.ended(o.cl_id).value_or(Journal::End::Unclear)) {
    case Journal::End::Filled:  // 成交回报已经给过，不能再给一次
    case Journal::End::Unclear: // 说不准
        return std::nullopt;
    case Journal::End::Canceled:
    case Journal::End::Expired:
        return i.exec(o, OrderStatus::Canceled);
    case Journal::End::Rejected:
        return i.exec(o, OrderStatus::Rejected);
    case Journal::End::NotFound:
        return i.not_found(o);
    }
    return std::nullopt;
}

void Client::stop() {
    impl_->rpc.stop();
}

} // namespace quant::venues::uniswap_v3

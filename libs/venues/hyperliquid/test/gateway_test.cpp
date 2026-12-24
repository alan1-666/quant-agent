// 网关跑在自己的线程上，假交易所跑在测试线程上。测试只等条件，不睡固定时间。
// 交易所的时间（chain_ms）由测试往前拨，所以不用真的等一分钟。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "fake_exchange.hpp"
#include "quant/venues/hyperliquid/gateway.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::venues::hyperliquid;
using namespace quant::venues::hyperliquid::test;
using Cmd = GatewayCmd::Kind;
using State = MdStatus::State;

namespace {

constexpr std::int64_t kMinuteMs = 60'000, kHourMs = 60 * kMinuteMs;
constexpr std::uint32_t kBtc = 4, kEth = 5;

Instrument btc() {
    return {.id = kBtc,
            .venue = "hyperliquid",
            .symbol = "BTC",
            .kind = core::Kind::Perp,
            .price_exp = 1,
            .qty_exp = 5,
            .tick = 1,
            .lot = 1,
            .min_notional = 10 * kMoneyOne,
            .maker_fee = 15'000,
            .taker_fee = 45'000,
            .slippage = 0,
            .pool = {},
            .price_from = {}};
}
Instrument eth() {
    Instrument i = btc();
    i.id = kEth;
    i.symbol = "ETH";
    i.price_exp = 2;
    i.qty_exp = 4;
    return i;
}

class Sink : public venues::EventSink {
public:
    void on_event(const Msg& m) override {
        std::lock_guard lock(mutex_);
        all_.push_back(m);
    }
    void on_raw(std::int64_t, std::uint32_t, std::span<const char>) override {
        std::lock_guard lock(mutex_);
        ++raw_;
    }
    template <class T> std::vector<T> get() const {
        std::lock_guard lock(mutex_);
        std::vector<T> out;
        for (const auto& m : all_)
            if (const T* x = std::get_if<T>(&m))
                out.push_back(*x);
        return out;
    }
    std::vector<Msg> all() const {
        std::lock_guard lock(mutex_);
        return all_;
    }
    void clear() {
        std::lock_guard lock(mutex_);
        all_.clear();
    }
    int raw() const {
        std::lock_guard lock(mutex_);
        return raw_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<Msg> all_;
    int raw_ = 0;
};

evm::PrivateKey test_key(int i) { // 现场算出来的，没有对应任何真钱包
    return evm::PrivateKey(evm::keccak256("quant-hyperliquid-test-" + std::to_string(i)).be);
}
evm::Address test_address(int i) {
    return test_key(100 + i).address();
}

class HyperliquidGateway : public net::test::NetTest {
protected:
    FakeExchange ex{io};
    Sink sink;
    std::mutex log_mutex;
    std::string log_text;
    std::unique_ptr<venues::Gateway> gw;
    std::string user = evm::to_hex(test_address(1).bytes);
    std::int64_t from_ms = now_ms() / kMinuteMs * kMinuteMs - 10 * kMinuteMs;

    ~HyperliquidGateway() override {
        if (gw)
            gw->stop();
    }

    Config config(int accounts = 1) {
        Config c;
        c.market = {.instruments = {btc()}, .bars_from_ns = from_ms * 1'000'000};
        c.client = {.api = ex.server.endpoint(), .mainnet = false};
        c.log = [this](std::string_view s) {
            std::lock_guard lock(log_mutex);
            log_text += std::string(s) + "\n";
        };
        for (int i = 1; i <= accounts; ++i) {
            const auto master = test_address(i);
            c.accounts.push_back({.account_id = static_cast<std::uint32_t>(i),
                                  .api_key = test_key(i),
                                  .master = master,
                                  .leverage = 3});
            ex.users[evm::to_hex(master.bytes)];
            ex.agents[evm::to_hex(test_key(i).address().bytes)] = evm::to_hex(master.bytes);
        }
        return c;
    }
    std::string logs() {
        std::lock_guard lock(log_mutex);
        return log_text;
    }
    bool logged(const std::string& text) { return logs().find(text) != std::string::npos; }

    void start(Config c) {
        gw = make_gateway(std::move(c));
        gw->start(sink);
    }
    State venue_state() const {
        State s = State::Unavailable;
        for (const auto& m : sink.get<MdStatus>())
            if (m.instrument_id == 0)
                s = m.state;
        return s;
    }
    // 场所级的状态报过几次。单个品种的状态另算，行情一到它自己会变
    auto venue_reports() const {
        return std::ranges::count(sink.get<MdStatus>(), 0u, &MdStatus::instrument_id);
    }
    bool bbo_flowing() { // 每等一会儿推一次，网关才知道交易所的时间
        if (now_ms() - last_bbo_ > 20) {
            last_bbo_ = now_ms();
            ex.bbo();
            // K 线的推送只到一半：真的交易所也会漏掉一分钟里最后几笔
            if (!ex.quiet.contains(minute()))
                ex.push("candle", "BTC", ex.candle("BTC", minute(), "0.2"));
        }
        return true;
    }
    template <class Pred> [[nodiscard]] bool wait(Pred pred) {
        asio::steady_timer beat(io);
        std::function<void()> next = [&] {
            beat.expires_after(std::chrono::milliseconds(5));
            beat.async_wait([&](const boost::system::error_code& ec) {
                if (!ec)
                    next();
            });
        };
        next();
        const bool ok = run_until([&] { return bbo_flowing() && pred(); });
        beat.cancel();
        io.restart();
        io.poll(); // 让被取消的定时器收尾，它引用着这里的局部变量
        EXPECT_TRUE(ok) << logs();
        return ok;
    }
    [[nodiscard]] bool wait_ok() {
        return wait([&] { return venue_state() == State::Ok; });
    }

    static OrderRequest request(std::uint64_t id, OrderKind kind = OrderKind::PostOnly,
                                std::int64_t qty = 100, std::int64_t price = 463'670) {
        return {.cl_id = id,
                .instrument_id = kBtc,
                .side = Side::Buy,
                .kind = kind,
                .price = price,
                .qty = qty};
    }
    void send(Cmd kind, const OrderRequest& r, std::uint32_t account = 1) {
        gw->send({.sent_ns = 0, .kind = kind, .account_id = account, .order = r});
    }
    std::vector<ExecReport> reports(std::uint64_t cl_id, std::uint32_t account = 1) const {
        std::vector<ExecReport> out;
        for (const auto& e : sink.get<Exec>())
            if (e.report.cl_id == cl_id && e.account_id == account)
                out.push_back(e.report);
        return out;
    }
    std::vector<OrderStatus> statuses(std::uint64_t cl_id, std::uint32_t account = 1) const {
        std::vector<OrderStatus> out;
        for (const auto& r : reports(cl_id, account))
            out.push_back(r.status);
        return out;
    }
    [[nodiscard]] bool wait_status(std::uint64_t cl_id, OrderStatus s, std::uint32_t account = 1) {
        return wait([&] {
            const auto all = statuses(cl_id, account);
            return !all.empty() && all.back() == s;
        });
    }
    // 边等边让交易所的时间往前走。只拨一次不行：网关可能先看到拨过的时间、后收到结束的推送，
    // 那就再也等不到「又走了 2 秒」
    [[nodiscard]] bool wait_canceled_while_chain_moves(std::uint64_t cl_id) {
        return wait([&] {
            ex.chain_ms += 20;
            const auto all = statuses(cl_id);
            return !all.empty() && all.back() == OrderStatus::Canceled;
        });
    }
    // 让网关再走几圈，确认没有多余的回报：等它再答一次快照，此前的都处理完了
    [[nodiscard]] bool settle(std::uint32_t account = 1) {
        const std::uint64_t id = ++fence_;
        send(Cmd::Snapshot, {.cl_id = id}, account);
        return wait([&] {
            const auto all = sink.get<AccountState>();
            return std::ranges::any_of(
                all, [&](const auto& a) { return a.snapshot_id == static_cast<std::int64_t>(id); });
        });
    }
    int asked(const std::string& type) const {
        return static_cast<int>(
            std::ranges::count_if(ex.infos, [&](const json& q) { return q["type"] == type; }));
    }
    // 之后至少又查了 n 次
    [[nodiscard]] bool wait_asked(const std::string& type, int n) {
        const int before = asked(type);
        return wait([&] { return asked(type) >= before + n; });
    }
    std::string metrics() const {
        std::string out;
        gw->write_metrics(out);
        return out;
    }
    double metric(const std::string& name) const {
        const std::string text = metrics(),
                          key = "quant_gateway_" + name + "{venue=\"hyperliquid\"} ";
        const auto at = text.find(key);
        return at == text.npos ? -1 : std::stod(text.substr(at + key.size()));
    }
    // 直接放进交易所的一张单，不推送
    json& exchange_order(std::uint64_t cl_id, std::int64_t time_ms, bool reduce_only = false) {
        ex.users[user].orders.push_back({{"order",
                                          {{"coin", "BTC"},
                                           {"side", "B"},
                                           {"limitPx", "46367.0"},
                                           {"sz", "0.001"},
                                           {"oid", 70 + cl_id},
                                           {"timestamp", time_ms},
                                           {"origSz", "0.001"},
                                           {"reduceOnly", reduce_only},
                                           {"cloid", cloid_of(cl_id)}}},
                                         {"status", "open"},
                                         {"statusTimestamp", time_ms}});
        return ex.users[user].orders.back();
    }
    std::optional<Funding> last_predicted() const { // 最近一条是预测的费率才算
        const auto all = sink.get<Funding>();
        return all.empty() || all.back().settled ? std::nullopt : std::optional(all.back());
    }
    void expect_contiguous(std::int64_t upto_ms) const {
        const auto bars = sink.get<Kline>();
        ASSERT_FALSE(bars.empty());
        std::int64_t want = from_ms;
        for (const auto& k : bars) {
            EXPECT_EQ(k.open_time_ns, want * 1'000'000);
            want += kMinuteMs;
        }
        EXPECT_EQ(want, upto_ms);
    }
    std::int64_t minute() const { return ex.chain_ms / kMinuteMs * kMinuteMs; }

private:
    std::int64_t last_bbo_ = 0;
    std::uint64_t fence_ = 1'000'000;
};

using enum OrderStatus;
using Statuses = std::vector<OrderStatus>;

// ---- 行情 ----

TEST_F(HyperliquidGateway, BackfillThenLiveWithoutGapOrDuplicate) {
    ex.chain_ms = minute() + 30'000;
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const auto first = std::get<MdStatus>(sink.all().at(0));
    EXPECT_EQ(first.instrument_id, 0u); // 连上之前先报场所不可用
    EXPECT_EQ(first.state, State::Unavailable);
    expect_contiguous(minute()); // 没收完的这一根不给
    for (const auto& k : sink.get<Kline>())
        EXPECT_EQ(k.backfill, 1u);

    const std::size_t before = sink.get<Kline>().size();
    // 过了整点但不到 1 秒：还不算收盘
    ex.chain_ms = minute() + kMinuteMs + 900;
    const std::size_t asked = ex.infos.size();
    ex.bbo();
    ASSERT_TRUE(wait([&] { return sink.get<Bbo>().back().exch_ts == ex.chain_ms * 1'000'000; }));
    EXPECT_EQ(sink.get<Kline>().size(), before);
    EXPECT_EQ(ex.infos.size(), asked);
    ex.chain_ms += 200;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    EXPECT_EQ(sink.get<Kline>().back().backfill, 0u);
    ex.chain_ms += kMinuteMs;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 2; }));
    expect_contiguous(minute());
    const auto k = sink.get<Kline>().back();
    EXPECT_EQ(k.close, FakeExchange::close_of(minute() - kMinuteMs) * 10);
    EXPECT_EQ(k.volume, 150'000);
}

TEST_F(HyperliquidGateway, QuietMinutesBecomeFlatBars) {
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const std::int64_t quiet = minute() + kMinuteMs;
    ex.quiet = {quiet, quiet + kMinuteMs, quiet + 2 * kMinuteMs}; // 第三根还没过完
    const std::size_t before = sink.get<Kline>().size();
    ex.chain_ms = quiet + 2 * kMinuteMs + 2'500; // 第二根过了收盘 2.5 秒，还不能断定没有成交
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 2; }));
    ex.chain_ms += 1'000;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 3; }));
    const auto bars = sink.get<Kline>();
    EXPECT_EQ(bars.back().close, bars[before].close);
    EXPECT_EQ(bars.back().volume, 0);
    // 之后又有成交，交易所把平线补出来了，内容和我们自己补的一样
    ex.quiet.erase(quiet + 2 * kMinuteMs);
    ex.chain_ms = quiet + 3 * kMinuteMs + 1'500;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 4; }));
    expect_contiguous(minute());
    EXPECT_FALSE(logged("不一样")) << logs();
}

TEST_F(HyperliquidGateway, ReconnectFillsMissedBars) {
    start(config(0));
    ASSERT_TRUE(wait_ok());
    ex.drop("bbo", "BTC");
    ASSERT_TRUE(wait([&] { return venue_state() == State::Unavailable; }));
    ex.chain_ms = minute() + 4 * kMinuteMs + 1'500;
    ASSERT_TRUE(wait([&] {
        return venue_state() == State::Ok &&
               sink.get<Kline>().back().open_time_ns == (minute() - kMinuteMs) * 1'000'000;
    }));
    expect_contiguous(minute());
    // 断线期间收盘的都算补的，哪怕最后一根才收盘 1.5 秒；连上之后收盘的不算
    EXPECT_EQ(sink.get<Kline>().back().backfill, 1u);
    const std::size_t before = sink.get<Kline>().size();
    ex.chain_ms += kMinuteMs;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    EXPECT_EQ(sink.get<Kline>().back().backfill, 0u);
    const std::string text = metrics(), name = "quant_gateway_reconnects_total{venue=";
    EXPECT_NE(text.find(name + "\"hyperliquid\",stream=\"market\"} "), std::string::npos);
    EXPECT_EQ(text.find("stream=\"market\"} 0\n"), std::string::npos);
}

// 查询的节点比推送慢：一分钟过完了，它给的这一分钟还是半根。不能当收盘的线发出去。
TEST_F(HyperliquidGateway, HalfBarFromLaggingNodeIsHeldBack) {
    ex.chain_ms = minute() + 30'000;
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const std::size_t before = sink.get<Kline>().size();
    const std::int64_t m = minute();
    auto expect_real_bar = [&](std::size_t n) {
        ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == n; }));
        EXPECT_EQ(sink.get<Kline>().back().volume, 150'000);
        EXPECT_FALSE(logged("不一样")) << logs();
    };
    // 推送里已经有下一分钟的线，回答里没有
    ex.rest_ms = m + 59'000;
    ex.chain_ms = m + kMinuteMs + 4'000;
    ASSERT_TRUE(wait_asked("candleSnapshot", 2));
    EXPECT_EQ(sink.get<Kline>().size(), before);
    EXPECT_TRUE(logged("REST 比推送旧"));
    ex.rest_ms.reset();
    expect_real_bar(before + 1);

    // 下一分钟没有成交，但推送里这一分钟的量已经比回答里的大
    ex.quiet = {m + 2 * kMinuteMs};
    ex.push("candle", "BTC", ex.candle("BTC", m + kMinuteMs));
    ex.rest_ms = m + kMinuteMs + 59'000;
    ex.chain_ms = m + 2 * kMinuteMs + 4'000;
    ASSERT_TRUE(wait_asked("candleSnapshot", 2));
    EXPECT_EQ(sink.get<Kline>().size(), before + 1);
    ex.rest_ms.reset();
    ex.quiet.clear();
    expect_real_bar(before + 2);
    expect_contiguous(m + 2 * kMinuteMs);
}

// 启动（或重连）时刚好赶上一分钟收盘，查询的节点又慢：最后那半根也不能放
TEST_F(HyperliquidGateway, HalfBarAtStartIsHeldBack) {
    const std::int64_t m = minute();
    ex.chain_ms = m + kMinuteMs + 2'000;
    ex.quiet = {m + kMinuteMs}; // 新的一分钟还没有成交，推送里看不出节点慢
    ex.rest_ms = m + 59'000;
    start(config(0));
    // 每小时最后一分钟跑的话，交易所这时过了整点，刚结算的那次要有标记价格才给，K 线在等它
    ASSERT_TRUE(wait([&] { return ex.subscribed("activeAssetCtx", "BTC") == 1; }));
    ex.ctx();
    ASSERT_TRUE(wait_ok());
    expect_contiguous(m);
    ex.rest_ms.reset();
    ex.quiet.clear();
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().back().open_time_ns == m * 1'000'000; }));
    EXPECT_EQ(sink.get<Kline>().back().volume, 150'000);
    expect_contiguous(m + kMinuteMs);
}

// 哪一边都还没有下一分钟的线：分不出是没有成交还是节点慢，过了收盘 3 秒才认
TEST_F(HyperliquidGateway, LastBarWithoutNewerOneWaitsThreeSeconds) {
    ex.chain_ms = minute() + 30'000;
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const std::int64_t m = minute() + kMinuteMs; // 这一分钟推送全程连着
    ex.chain_ms = m + 1'500;
    ASSERT_TRUE(
        wait([&] { return sink.get<Kline>().back().open_time_ns / 1'000'000 == m - kMinuteMs; }));
    const std::size_t before = sink.get<Kline>().size();
    ex.quiet = {m + kMinuteMs};
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "candleSnapshot")
            return {};
        return FakeExchange::Reply{.body = json::array({ex.candle("BTC", m)}).dump()};
    };
    const int before_asked = asked("candleSnapshot");
    ex.chain_ms = m + kMinuteMs + 2'900;
    ASSERT_TRUE(wait([&] { return sink.get<Bbo>().back().exch_ts == ex.chain_ms * 1'000'000; }));
    // 盘口每 20 毫秒推一次，60 次之后早就过了两次拉取之间的 1 秒
    ASSERT_TRUE(
        wait([&, seen = sink.get<Bbo>().size()] { return sink.get<Bbo>().size() > seen + 60; }));
    EXPECT_EQ(sink.get<Kline>().size(), before);
    EXPECT_EQ(asked("candleSnapshot"), before_asked); // 早去也认定不了，不白费额度
    ex.chain_ms += 200;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    EXPECT_EQ(sink.get<Kline>().back().volume, 150'000);
}

// 推送里见过成交的分钟，REST 再怎么慢也不能自己补一根平线：发出去就改不回来了
TEST_F(HyperliquidGateway, NoInventedFlatBarWhenPushSawTrades) {
    ex.chain_ms = minute() + 30'000;
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const std::size_t before = sink.get<Kline>().size();
    const std::int64_t m = minute();
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "candleSnapshot")
            return {};
        return FakeExchange::Reply{
            .body = json::array({ex.candle("BTC", m - kMinuteMs)}).dump()}; // 停在上一分钟
    };
    ex.chain_ms = m + kMinuteMs + 20'000; // 下一分钟的推送也来了
    ASSERT_TRUE(wait_asked("candleSnapshot", 2));
    EXPECT_EQ(sink.get<Kline>().size(), before);
    ex.hook = {};
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    EXPECT_EQ(sink.get<Kline>().back().volume, 150'000);
    EXPECT_FALSE(logged("不一样")) << logs();
}

// 订阅被拒一次（例如这个 IP 订阅的用户满了），名额空出来之后要自己恢复
TEST_F(HyperliquidGateway, RejectedSubscriptionIsRetried) {
    std::set<std::string> denied;
    ex.deny = [&](const std::string& type) {
        return (type == "orderUpdates" || type == "candle") && denied.insert(type).second;
    };
    start(config());
    ASSERT_TRUE(wait_ok());
    EXPECT_EQ(denied.size(), 2u);
    EXPECT_TRUE(logged("Cannot track more than 10"));
    EXPECT_EQ(ex.subscribed("orderUpdates", user), 1);
    EXPECT_EQ(ex.subscribed("userFills", user), 1); // 已经确认的不重发，连接也没换
}

TEST_F(HyperliquidGateway, TwoInstruments) {
    Config c = config();
    c.market.instruments.push_back(eth());
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    auto last = [&](std::uint32_t id) {
        State s = State::Unavailable;
        for (const auto& m : sink.get<MdStatus>())
            if (m.instrument_id == id)
                s = m.state;
        return s;
    };
    ASSERT_TRUE(wait([&] { return last(kBtc) == State::Ok; }));
    EXPECT_EQ(last(kEth), State::Stale); // 只有 BTC 的盘口在动
    ex.push("bbo", "ETH",
            {{"coin", "ETH"},
             {"time", ex.chain_ms},
             {"bbo",
              {{{"px", "1500.5"}, {"sz", "1.5"}, {"n", 3}},
               {{"px", "1500.6"}, {"sz", "0.25"}, {"n", 1}}}}});
    ASSERT_TRUE(wait([&] { return last(kEth) == State::Ok; }));
    std::size_t eth_bars = 0;
    for (const auto& k : sink.get<Kline>())
        eth_bars += k.instrument_id == kEth;
    EXPECT_EQ(eth_bars, sink.get<Kline>().size() / 2);
    OrderRequest r = request(1);
    r.instrument_id = kEth;
    r.price = 150'050;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(1, New));
    EXPECT_EQ(ex.actions.back()["orders"][0]["a"], 1);
    EXPECT_EQ(ex.actions.back()["orders"][0]["p"], "1500.5");
    EXPECT_EQ(ex.actions.back()["orders"][0]["s"], "0.01");
}

TEST_F(HyperliquidGateway, ChangedBarIsCountedNotReemitted) {
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const std::size_t before = sink.get<Kline>().size();
    // 上一根的内容变了：保留先发的，计数并记日志
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "candleSnapshot")
            return {};
        json a = ex.candle("BTC", minute() - 2 * kMinuteMs),
             b = ex.candle("BTC", minute() - kMinuteMs);
        a["v"] = "9.0";
        return FakeExchange::Reply{
            .body = json::array({a, b, ex.candle("BTC", minute(), "0.3")}).dump()};
    };
    ex.chain_ms = minute() + kMinuteMs + 1'500;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    ASSERT_TRUE(wait([&] { return logged("不一样"); }));
    EXPECT_EQ(metric("bar_conflicts_total"), 1);
}

TEST_F(HyperliquidGateway, MissingHistoryIsReportedNotHidden) {
    ex.oldest_bar = from_ms + 3 * kMinuteMs;
    start(config(0));
    ASSERT_TRUE(wait([&] { return logged("缺最前面 3 根"); }));
    EXPECT_TRUE(sink.get<Kline>().empty());
    EXPECT_EQ(venue_state(), State::Unavailable);
}

TEST_F(HyperliquidGateway, FundingPredictedAndSettled) {
    start(config(0));
    ASSERT_TRUE(wait_ok());
    ex.ctx();
    ASSERT_TRUE(wait([&] { return last_predicted().has_value(); }));
    const Funding predicted = *last_predicted();
    EXPECT_EQ(predicted.rate, 449); // 0.0000044917
    EXPECT_EQ(predicted.mark, 463'675);
    EXPECT_EQ(predicted.index, 463'700);
    const std::int64_t hour = predicted.next_ns / 1'000'000;
    EXPECT_EQ(hour % 3'600'000, 0);
    ex.chain_ms = hour + 2'500;
    ASSERT_TRUE(wait([&] { return sink.get<Funding>().back().settled == 1; }));
    const auto settled = sink.get<Funding>().back();
    EXPECT_EQ(settled.next_ns, predicted.next_ns);
    EXPECT_EQ(settled.rate, 1'250);
    EXPECT_EQ(settled.index, 463'700);
}

// 启动时先补已经结算过的费率，一条不漏、从旧到新，然后才给第一根 K 线：
// 策略预热时看到的费率和一直没停过的一样。
TEST_F(HyperliquidGateway, SettledFundingComesBeforeHistoryBars) {
    const std::int64_t last = ex.chain_ms / kHourMs * kHourMs;
    ex.chain_ms = last + 500; // 刚过整点
    from_ms = last - 30 * kHourMs + 7 * kMinuteMs;
    ex.hook = [&, n = 0](const json& q) mutable -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "fundingHistory")
            return {};
        if (++n == 1) // 头一次取不到：要重来，不能当成没有
            return FakeExchange::Reply{.status = 500};
        ex.settle_lag_ms = n == 2 ? 1'000 : 0; // 第二次还查不到最近的那次：也要等到它
        return {};
    };
    start(config(0));
    ASSERT_TRUE(wait([&] { return logged("拉资金费失败"); }));
    ex.ctx(); // 现在的价不能写到历史上
    EXPECT_EQ(asked("candleSnapshot"), 0);
    EXPECT_EQ(venue_state(), State::Unavailable);
    ASSERT_TRUE(wait_ok());
    expect_contiguous(minute());
    std::int64_t want = from_ms / kHourMs * kHourMs; // 第一根线那时有效的也要有
    for (const auto& m : sink.all()) {
        if (std::holds_alternative<Kline>(m))
            break;
        const auto* f = std::get_if<Funding>(&m);
        if (!f || !f->settled)
            continue;
        EXPECT_EQ(f->next_ns, want * 1'000'000);
        EXPECT_EQ(f->settled, 2u);
        EXPECT_EQ(f->rate, 1'250);
        EXPECT_EQ(f->mark, 0); // 这个接口不给
        want += kHourMs;
    }
    EXPECT_EQ(want, last + kHourMs);
    EXPECT_EQ(sink.get<Funding>().size(), 32u); // 加上推来的那条
}

// 刚过整点启动，而这个点交易所一直没有给结算。K 线等到过了一分钟、再问一次还是没有，就放：
// 一直等的话，要到下一个整点场所才能用。
TEST_F(HyperliquidGateway, HourWithoutSettlementHoldsBarsForAMinuteOnly) {
    const std::int64_t hour = ex.chain_ms / kHourMs * kHourMs;
    from_ms = hour - 10 * kMinuteMs;
    ex.chain_ms = hour + 55'000;
    ex.settle_lag_ms = kHourMs; // 只查得到上一个整点的
    start(config(0));
    ASSERT_TRUE(wait([&] { return logged("还没给全"); }));
    EXPECT_EQ(asked("candleSnapshot"), 0);
    ex.chain_ms = hour + kMinuteMs + 5'000;
    ASSERT_TRUE(wait_ok());
    expect_contiguous(minute());
    EXPECT_EQ(sink.get<Funding>().size(), 1u);
}

// 本机的钟慢，以为还没到整点；按交易所的钟，启动时这个整点已经结算过了，是历史，账户不能记。
// 推送里的「下一次」也按交易所的钟，不能还说是这个整点。
TEST_F(HyperliquidGateway, StartIsJudgedByTheExchangeClock) {
    const std::int64_t hour = (now_ms() / kHourMs + 1) * kHourMs;
    ex.chain_ms = hour + 5'000;
    start(config(0));
    ASSERT_TRUE(wait_ok());
    const auto history = sink.get<Funding>();
    ASSERT_FALSE(history.empty());
    EXPECT_EQ(history.back().next_ns, hour * 1'000'000);
    EXPECT_EQ(history.back().settled, 2u);
    ex.ctx();
    ASSERT_TRUE(wait([&] { return last_predicted().has_value(); }));
    EXPECT_EQ(last_predicted()->next_ns, (hour + kHourMs) * 1'000'000);
    EXPECT_EQ(last_predicted()->exch_ts, ex.chain_ms * 1'000'000);
}

// 补历史时正好过了整点，标记价格还没推来过。这一次账户要记账，没有价格就会记成 0 元，而且不会再记，
// 所以等第一条推送来了再给，K 线也等着。历史的那些照给。
TEST_F(HyperliquidGateway, LiveSettlementWaitsForMarkPrice) {
    const std::int64_t hour = (now_ms() / kHourMs + 1) * kHourMs; // 启动后的第一个整点
    ex.chain_ms = hour - 5'000;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "fundingHistory")
            ex.chain_ms = hour + 5'000;
        return {};
    };
    start(config(0));
    ASSERT_TRUE(wait([&] { return logged("等标记价格推来"); }));
    const auto history = sink.get<Funding>();
    EXPECT_FALSE(history.empty());
    EXPECT_TRUE(std::ranges::all_of(history, [](const Funding& f) { return f.settled == 2; }));
    EXPECT_TRUE(sink.get<Kline>().empty());
    ex.ctx();
    ASSERT_TRUE(wait_ok());
    const auto all = sink.get<Funding>();
    const auto live = std::ranges::find(all, 1u, &Funding::settled);
    ASSERT_NE(live, all.end());
    EXPECT_EQ(live->next_ns, hour * 1'000'000);
    EXPECT_EQ(live->mark, 463'675);
}

// 断线跨过几次结算，重连之后一次一次都补上，算刚结算的。
TEST_F(HyperliquidGateway, SettlementsDuringAnOutageAreAllRecovered) {
    start(config(0));
    ASSERT_TRUE(wait_ok());
    ex.ctx();
    ASSERT_TRUE(wait([&] { return last_predicted().has_value(); }));
    const std::int64_t next = last_predicted()->next_ns;
    const std::size_t before = sink.get<Funding>().size();
    ex.drop("bbo", "BTC");
    ASSERT_TRUE(wait([&] { return venue_state() == State::Unavailable; }));
    ex.chain_ms = next / 1'000'000 + 2 * kHourMs + 2'500;
    ASSERT_TRUE(wait([&] { return sink.get<Funding>().size() == before + 3; }));
    const auto all = sink.get<Funding>();
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(all[before + i].settled, 1u);
        EXPECT_EQ(all[before + i].next_ns, next + static_cast<std::int64_t>(i) * 3'600'000'000'000);
        EXPECT_EQ(all[before + i].mark, 463'675);
    }
}

// 被限频要数得出来，指标名和另外两家一样，告警规则和看板才看得到
TEST_F(HyperliquidGateway, RateLimitedResponsesAreCounted) {
    int refused = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "meta")
            return {};
        ++refused;
        return FakeExchange::Reply{.status = 429};
    };
    start(config(0));
    EXPECT_EQ(metric("rate_limited_total"), 0);
    ASSERT_TRUE(wait([&] { return logged("拉品种信息失败"); }));
    EXPECT_EQ(metric("rate_limited_total"), refused);
}

TEST_F(HyperliquidGateway, RawFramesAndBadFrames) {
    Config c = config(0);
    c.market.raw = true;
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    EXPECT_GT(sink.raw(), 0);
    ex.push_raw("bbo", "BTC",
                R"({"channel":"bbo","data":{"coin":"BTC","time":1,"bbo":[{"px":"0"},)");
    ex.push_raw("bbo", "BTC", R"({"channel":"bbo","data":{"coin":"DOGE"}})");
    ASSERT_TRUE(wait([&] { return logged("没有订阅的品种"); }));
    for (const auto& b : sink.get<Bbo>())
        EXPECT_GT(b.bid, 0);
    EXPECT_EQ(venue_state(), State::Ok);
}

// ---- 配置和启动核对 ----

TEST_F(HyperliquidGateway, BadConfigThrows) {
    auto expect_bad = [&](auto change, const std::string& why) {
        Config c = config(2);
        change(c);
        try {
            (void)make_gateway(std::move(c));
            ADD_FAILURE() << "应当拒绝：" << why;
        } catch (const std::invalid_argument& e) {
            EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
        }
    };
    expect_bad([](Config& c) { c.market.instruments.clear(); }, "没有品种");
    expect_bad([](Config& c) { c.market.instruments[0].venue = "binance_um"; }, "永续");
    expect_bad([](Config& c) { c.market.instruments[0].price_exp = 2; }, "小数位");
    expect_bad([](Config& c) { c.market.instruments.push_back(btc()); }, "重复");
    expect_bad([](Config& c) { c.market.bars_from_ns = 0; }, "起点");
    expect_bad([](Config& c) { c.market.bars_from_ns -= 5'000 * 60'000'000'000; }, "会缺 1");
    expect_bad([](Config& c) { c.accounts[1].account_id = 1; }, "重复");
    expect_bad([](Config& c) { c.accounts[0].leverage = 0; }, "杠杆");
    expect_bad([](Config& c) { c.accounts[0].master = c.accounts[0].api_key.address(); }, "主钱包");
    expect_bad([](Config& c) { c.weight_per_minute = 5'000; }, "1200");
    expect_bad([](Config& c) { c.client = {.mainnet = false}; }, "对不上");
}

TEST_F(HyperliquidGateway, RefusesAccountThatDoesNotMatch) {
    const std::vector<std::pair<std::function<void()>, std::string>> cases{
        {[&] { ex.agents.clear(); }, "不是这个主账户授权的"},
        {[&] { ex.users[user].leverage = 5; }, "应当是全仓 3 倍，交易所那边是全仓 5 倍"},
        {[&] { ex.users[user].margin_type = "isolated"; }, "逐仓"},
        {[&] { ex.users[user].mode = "unifiedAccount"; }, "统一保证金"},
    };
    for (const auto& [change, why] : cases) {
        Config c = config();
        ex.users[user] = {};
        change();
        start(std::move(c));
        ASSERT_TRUE(wait([&, &why = why] { return logged(why); }));
        send(Cmd::New, request(1));
        ASSERT_TRUE(wait([&] { return !reports(1).empty(); }));
        EXPECT_EQ(statuses(1), Statuses{Rejected});
        EXPECT_EQ(venue_state(), State::Unavailable);
        gw->stop();
        gw.reset();
        sink.clear();
        log_text.clear();
    }
    EXPECT_TRUE(ex.actions.empty()); // 一个交易动作都没发
}

TEST_F(HyperliquidGateway, UnknownAccountThrowsAndStopIsRepeatable) {
    start(config());
    EXPECT_THROW(send(Cmd::New, request(1), 9), std::invalid_argument);
    EXPECT_EQ(gw->venue(), Venue::Hyperliquid);
    const std::int64_t beat = gw->heartbeat_ns();
    ASSERT_TRUE(wait([&] { return gw->heartbeat_ns() > beat; }));
    gw->stop();
    const std::size_t n = sink.all().size();
    gw->stop();
    bool ran = false;
    gw->post([&] { ran = true; });
    send(Cmd::New, request(1));
    EXPECT_FALSE(ran);
    EXPECT_EQ(sink.all().size(), n);
}

// ---- 下单 ----

TEST_F(HyperliquidGateway, PostOnlyRestsThenFillsInParts) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    // 先设好死人开关，再把单放出去
    ASSERT_EQ(ex.actions.size(), 2u);
    EXPECT_EQ(ex.actions[0]["type"], "scheduleCancel");
    EXPECT_NEAR(static_cast<double>(ex.actions[0]["time"].get<std::int64_t>() - now_ms()), 60'000,
                5'000);
    const json& o = ex.actions[1]["orders"][0];
    EXPECT_EQ(o.dump(), R"({"a":0,"b":true,"p":"46367","s":"0.001","r":false,)"
                        R"("t":{"limit":{"tif":"Alo"}},"c":")" +
                            cloid_of(7) + R"("})");
    EXPECT_FALSE(ex.actions[1]["expiresAfter"].is_null());

    ex.fill(user, cloid_of(7), "0.0004");
    ASSERT_TRUE(wait_status(7, PartiallyFilled));
    ex.fill(user, cloid_of(7), "0.0006");
    ASSERT_TRUE(wait_status(7, Filled));
    ASSERT_TRUE(settle());
    EXPECT_EQ(statuses(7), (Statuses{New, PartiallyFilled, Filled}));
    const auto r = reports(7)[1];
    EXPECT_EQ(r.fill_qty, 40);
    EXPECT_EQ(r.fill_price, 463'670);
    EXPECT_EQ(r.fee, 1'391'100);
    EXPECT_TRUE(r.is_maker);
    EXPECT_EQ(r.instrument_id, kBtc);

    EXPECT_EQ(metric("command_to_wire_seconds_count"), 1);
    EXPECT_EQ(metric("order_round_trip_seconds_count"), 1);
}

// 等死人开关设好的时间也算在「收到命令 → 写出去」里
TEST_F(HyperliquidGateway, CommandToWireIncludesDeadManWait) {
    start(config());
    ASSERT_TRUE(wait_ok());
    std::int64_t since = 0;
    ex.hold = [&](const json& q) {
        if (q["type"] != "scheduleCancel")
            return false;
        since = since ? since : now_ms();
        return now_ms() - since < 300;
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    EXPECT_GE(metric("command_to_wire_seconds_sum"), 0.29);
}

TEST_F(HyperliquidGateway, IocFullPartialAndNone) {
    start(config());
    ASSERT_TRUE(wait_ok());
    OrderRequest full = request(1, OrderKind::Ioc);
    full.reduce_only = true;
    send(Cmd::New, full);
    ASSERT_TRUE(wait_status(1, Filled));
    EXPECT_EQ(statuses(1), Statuses{Filled});
    EXPECT_FALSE(reports(1)[0].is_maker);
    EXPECT_EQ(ex.count("scheduleCancel"), 0); // 吃单不需要死人开关
    EXPECT_EQ(ex.actions[0]["orders"][0]["r"], true);

    // 只成交一部分：官方报 filled，剩下的撤掉
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        exchange_order(2, now_ms());
        ex.fill(user, cloid_of(2), "0.0003", false);
        ex.finish(user, ex.users[user].orders.back(), "filled");
        return FakeExchange::Reply{
            .body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                    R"({"filled":{"totalSz":"0.0003","avgPx":"46367.0","oid":77}}]}}})"};
    };
    send(Cmd::New, request(2, OrderKind::Ioc));
    ASSERT_TRUE(wait_status(2, Canceled));
    EXPECT_EQ(statuses(2), (Statuses{PartiallyFilled, Canceled}));

    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        return FakeExchange::Reply{
            .body =
                R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"error":)"
                R"("Order could not immediately match against any resting orders. asset=0"}]}}})"};
    };
    send(Cmd::New, request(3, OrderKind::Ioc));
    ASSERT_TRUE(wait_status(3, Canceled)); // 不是拒单，不该让风控计数
}

TEST_F(HyperliquidGateway, CancelRestingOrder) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    send(Cmd::Cancel, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    ASSERT_TRUE(settle());
    EXPECT_EQ(statuses(7), (Statuses{New, Canceled}));
    EXPECT_EQ(ex.actions.back()["cancels"][0]["cloid"], cloid_of(7));
    send(Cmd::Cancel, request(7)); // 已经结束的
    ASSERT_TRUE(wait([&] { return reports(7).size() == 3; }));
    EXPECT_EQ(reports(7).back().reason, RejectReason::UnknownOrder);
}

TEST_F(HyperliquidGateway, CancelIsRetriedUntilThereIsAnAnswer) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    int tries = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "cancelByCloid" || ++tries > 1)
            return {};
        return FakeExchange::Reply{.drop = true};
    };
    send(Cmd::Cancel, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(tries, 2);
}

TEST_F(HyperliquidGateway, FillWinsRaceWithCancel) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "cancelByCloid" && (*ex.order(user, cloid_of(7)))["status"] == "open")
            ex.fill(user, cloid_of(7), "0.001"); // 撤单到之前刚好成交
        return {};
    };
    send(Cmd::Cancel, request(7));
    ASSERT_TRUE(wait([&] { return std::ranges::count(statuses(7), Filled) == 1; }));
    ASSERT_TRUE(settle());
    EXPECT_EQ(std::ranges::count(statuses(7), Canceled), 0);
    EXPECT_EQ(std::ranges::count(statuses(7), Filled), 1);
}

// 撤单命令来的时候，下单请求还没有回答：先记着，等有了结果再撤
TEST_F(HyperliquidGateway, CancelWaitsForInFlightOrder) {
    start(config());
    ASSERT_TRUE(wait_ok());
    int asked = 0;
    ex.hold = [&](const json& q) {
        if (q["type"] != "order")
            return false;
        if (++asked == 1)
            send(Cmd::Cancel, request(7));
        return asked < 50; // 压得够久：撤单要是抢着发，会先到
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), (Statuses{New, Canceled}));
    EXPECT_EQ(ex.count("cancelByCloid"), 1);
}

// 撤单成功了，撤销的推送却没来：自己去查
TEST_F(HyperliquidGateway, CancelWithoutPushIsLookedUp) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    ex.push_updates = false;
    send(Cmd::Cancel, request(7));
    ASSERT_TRUE(wait([&] { return ex.count("cancelByCloid") == 1; }));
    ex.push_updates = true; // 只是那一条丢了
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), (Statuses{New, Canceled}));
    EXPECT_EQ(ex.count("cancelByCloid"), 1);
}

// 下单结果不明时撤单，交易所说没有这张单：可能还在路上，不能就此认定它不在了
TEST_F(HyperliquidGateway, CancelOfUnknownOrderKeepsTryingWhileItMayLand) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        return FakeExchange::Reply{.status = 502, .body = "bad gateway"};
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait([&] { return logged("结果不明 7"); }));
    send(Cmd::Cancel, request(7));
    ASSERT_TRUE(wait([&] { return ex.count("cancelByCloid") == 1; }));
    exchange_order(7, now_ms()); // 这时候才到
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), Statuses{Canceled}); // 中间没有报过「没有这张单」
}

// 还在排队（等死人开关设好）的时候就撤了：根本不发出去
TEST_F(HyperliquidGateway, CancelBeforeSentDropsOrder) {
    start(config());
    ASSERT_TRUE(wait_ok());
    bool answer = false;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "scheduleCancel" && !std::exchange(answer, true)) {
            send(Cmd::Cancel, request(7));
            send(Cmd::New, request(8));
            send(Cmd::CancelAll, {});
        }
        return {};
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    ASSERT_TRUE(wait_status(8, Canceled));
    ASSERT_TRUE(settle());
    EXPECT_EQ(statuses(7), Statuses{Canceled});
    EXPECT_EQ(ex.count("order"), 0);
}

// 保护价算出来有 6 位有效数字。拒掉的话，熔断以后仓位就平不掉，所以往里收到合规的格子上。
TEST_F(HyperliquidGateway, ProtectivePriceIsRoundedInward) {
    start(config());
    ASSERT_TRUE(wait_ok());
    OrderRequest sell = request(1, OrderKind::Ioc, 100, 440'487);
    sell.side = Side::Sell;
    send(Cmd::New, sell);
    ASSERT_TRUE(wait_status(1, Filled));
    send(Cmd::New, request(2, OrderKind::Ioc, 100, 486'859));
    ASSERT_TRUE(wait_status(2, Filled));
    EXPECT_EQ((*ex.order(user, cloid_of(1)))["order"]["limitPx"], "44049"); // 最少收 44048.7
    EXPECT_EQ((*ex.order(user, cloid_of(2)))["order"]["limitPx"], "48685"); // 最多付 48685.9
}

TEST_F(HyperliquidGateway, LocalRejects) {
    start(config());
    ASSERT_TRUE(wait_ok());
    const std::vector<std::pair<OrderRequest, RejectReason>> cases{
        {request(1, OrderKind::PostOnly, 100, 463'671), RejectReason::BadPrice}, // 46367.1，6 位
        {request(2, OrderKind::PostOnly, 100, 0), RejectReason::BadPrice},
        {request(3, OrderKind::PostOnly, 0), RejectReason::BadQty},
        {request(4, OrderKind::PostOnly, 21), RejectReason::BelowMinNotional}, // 9.74 美元
    };
    for (const auto& [r, reason] : cases) {
        send(Cmd::New, r);
        ASSERT_TRUE(wait_status(r.cl_id, Rejected));
        EXPECT_EQ(reports(r.cl_id)[0].reason, reason) << r.cl_id;
    }
    OrderRequest other = request(5);
    other.instrument_id = 99;
    send(Cmd::New, other);
    ASSERT_TRUE(wait_status(5, Rejected));
    EXPECT_EQ(reports(5)[0].reason, RejectReason::UnknownInstrument);
    EXPECT_TRUE(ex.actions.empty());

    // 只减仓的小单不在本地拦：交易所说了算
    OrderRequest small = request(6, OrderKind::Ioc, 21);
    small.reduce_only = true;
    send(Cmd::New, small);
    ASSERT_TRUE(wait_status(6, Filled));
    send(Cmd::New, request(6));
    ASSERT_TRUE(wait([&] { return reports(6).size() == 2; }));
    EXPECT_EQ(reports(6)[1].reason, RejectReason::DuplicateId);
}

TEST_F(HyperliquidGateway, ExchangeRejects) {
    start(config());
    ASSERT_TRUE(wait_ok());
    const std::vector<std::pair<FakeExchange::Reply, RejectReason>> cases{
        {{.body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"error":)"
                  R"("Post only order would have immediately matched, bbo was 1@2. asset=0"}]}}})"},
         RejectReason::WouldCross},
        {{.body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"error":)"
                  R"("Insufficient margin to place order. asset=0"}]}}})"},
         RejectReason::InsufficientFunds},
        {{.body = R"({"status":"err","response":"User or API Wallet 0x00 does not exist."})"},
         RejectReason::None},
        {{.status = 422, .body = "Failed to deserialize the JSON body"}, RejectReason::None},
    };
    std::uint64_t id = 10;
    for (const auto& [reply, reason] : cases) {
        ex.hook = [&, &reply = reply](const json& q) -> std::optional<FakeExchange::Reply> {
            return q["type"] == "order" ? std::optional(reply) : std::nullopt;
        };
        send(Cmd::New, request(++id, OrderKind::Ioc));
        ASSERT_TRUE(wait_status(id, Rejected));
        EXPECT_EQ(reports(id).size(), 1u);
        EXPECT_EQ(reports(id)[0].reason, reason) << id;
    }
    // 私钥和签名不出现在日志里
    EXPECT_FALSE(logged("signature"));
}

// 动作额度快用完时只许减仓，留着撤单和平仓
TEST_F(HyperliquidGateway, LowActionQuotaAllowsOnlyReducing) {
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "userRateLimit")
            return {};
        return FakeExchange::Reply{
            .body = R"({"nRequestsUsed":9900,"nRequestsCap":10005,"nRequestsSurplus":0})"};
    };
    start(config());
    ASSERT_TRUE(wait_ok());
    ASSERT_TRUE(wait([&] { return logged("动作额度只剩 105 次"); }));
    send(Cmd::New, request(1, OrderKind::Ioc));
    ASSERT_TRUE(wait_status(1, Rejected));
    OrderRequest reduce = request(2, OrderKind::Ioc);
    reduce.reduce_only = true;
    send(Cmd::New, reduce);
    ASSERT_TRUE(wait_status(2, Filled));
    EXPECT_EQ(ex.count("order"), 1);
}

// ---- 只减仓的单被交易所缩小 ----
//
// 持仓变小时，交易所直接把只减仓单的剩余数量改小，不产生成交。主网的真实例子（12-24 查到）：
// 单 603966806806，origSz 0.12071、sz 0.04347、reduceOnlyCanceled，一笔成交都没有。

TEST_F(HyperliquidGateway, ShrunkReduceOnlyOrderStillEnds) {
    start(config());
    ASSERT_TRUE(wait_ok());
    OrderRequest r = request(7);
    r.reduce_only = true;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(7, New));
    json& o = *ex.order(user, cloid_of(7));
    ex.push_updates = false; // 真的成交了 0.0002，推送丢了
    ex.fill(user, cloid_of(7), "0.0002");
    ex.push_updates = true;
    const json fill = ex.users[user].fills.back();
    ex.users[user].fills.clear(); // 查询的节点也还没有
    o["order"]["sz"] = "0.0004";  // 另外 0.0004 是被缩掉的
    ex.chain_ms = now_ms();
    ex.finish(user, o, "reduceOnlyCanceled");
    // 交易所的时间还没走过 2 秒：查不到不等于没有，不能就此认定
    ASSERT_TRUE(wait_asked("userFillsByTime", 2));
    EXPECT_EQ(statuses(7), Statuses{New});
    ex.users[user].fills.push_back(fill);
    ex.chain_ms = now_ms() + 2'100;
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), (Statuses{New, PartiallyFilled, Canceled}));
    EXPECT_EQ(reports(7)[1].fill_qty, 20);
}

// 缩小之后还挂着：查实一次就行，不能一直查，会把限频额度占光
TEST_F(HyperliquidGateway, ShrunkRestingOrderIsCheckedOnce) {
    start(config());
    ASSERT_TRUE(wait_ok());
    OrderRequest r = request(7);
    r.reduce_only = true;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(7, New));
    json& o = *ex.order(user, cloid_of(7));
    o["order"]["sz"] = "0.0004";
    ex.push_order(user, o);
    ASSERT_TRUE(wait_asked("userFillsByTime", 1));
    ex.chain_ms = now_ms() + 5'000;
    ASSERT_TRUE(wait([&] { return logged("被交易所缩小了"); }));
    const int before = asked("userFillsByTime");
    ex.push_order(user, o); // 再推一遍同样的
    send(Cmd::Query, {.cl_id = 7, .instrument_id = kBtc});
    ASSERT_TRUE(wait([&] { return statuses(7).size() == 2; })); // core 问了就答
    ASSERT_TRUE(settle());
    EXPECT_EQ(asked("userFillsByTime"), before);
    ex.fill(user, cloid_of(7), "0.0001");
    ASSERT_TRUE(wait_status(7, PartiallyFilled));
    send(Cmd::Cancel, r);
    ASSERT_TRUE(wait_canceled_while_chain_moves(7));
    EXPECT_EQ(statuses(7), (Statuses{New, New, PartiallyFilled, Canceled}));
}

// 挂着的时候认定「是缩掉的」可能认错：成交查得特别慢。结束时要从头再核一遍，不能就少报一笔
TEST_F(HyperliquidGateway, ShrinkIsCheckedAgainWhenTheOrderEnds) {
    start(config());
    ASSERT_TRUE(wait_ok());
    OrderRequest r = request(7);
    r.reduce_only = true;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(7, New));
    json& o = *ex.order(user, cloid_of(7));
    auto& fills = ex.users[user].fills;
    ex.push_updates = false;
    ex.fill(user, cloid_of(7), "0.0006");
    ex.push_updates = true;
    const json late = std::exchange(fills, {});
    ex.push_order(user, o);
    ASSERT_TRUE(wait([&] {
        ex.chain_ms += 20;
        return logged("被交易所缩小了");
    }));
    for (const auto& f : late) // 其实是成交，这时候才到
        fills.push_back(f);
    ex.push_fills(user, late);
    ASSERT_TRUE(wait_status(7, PartiallyFilled));
    ex.push_updates = false;
    ex.fill(user, cloid_of(7), "0.0001"); // 这一笔的推送丢了
    ex.push_updates = true;
    ex.finish(user, o, "canceled");
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), (Statuses{New, PartiallyFilled, PartiallyFilled, Canceled}));
    EXPECT_EQ(reports(7)[2].fill_qty, 10);
}

// 只减仓的吃单比持仓大：官方报 filled、剩余 0，实际只成交了持仓那么多
TEST_F(HyperliquidGateway, ReduceOnlyIocLargerThanPosition) {
    start(config());
    ASSERT_TRUE(wait_ok());
    bool lost = false;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        const auto id = *cl_id_of(q["orders"][0]["c"].get<std::string>());
        json& o = exchange_order(id, now_ms(), true);
        ex.fill(user, cloid_of(id), "0.0003", false);
        o["order"]["sz"] = "0.0";
        ex.finish(user, o, "filled"); // 推送比下单的回答先到
        if (lost)
            return FakeExchange::Reply{.drop = true};
        return FakeExchange::Reply{
            .body = R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                    R"({"filled":{"totalSz":"0.0003","avgPx":"46367.0","oid":77}}]}}})"};
    };
    OrderRequest r = request(1, OrderKind::Ioc);
    r.reduce_only = true;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(1, Canceled)); // 回答里有准确的成交总数，不用再查
    EXPECT_EQ(statuses(1), (Statuses{PartiallyFilled, Canceled}));
    lost = true;
    r.cl_id = 2;
    send(Cmd::New, r);
    ASSERT_TRUE(wait_status(2, PartiallyFilled));
    ASSERT_TRUE(wait_canceled_while_chain_moves(2));
    EXPECT_EQ(statuses(2), (Statuses{PartiallyFilled, Canceled}));
}

// ---- 结果不明 ----

TEST_F(HyperliquidGateway, LostAnswerThenQueryFindsOrder) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.push_updates = false; // 推送也没来
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        exchange_order(7, now_ms()); // 单子受理了，但回答丢了
        return FakeExchange::Reply{.drop = true};
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait([&] { return logged("结果不明 7"); }));
    EXPECT_TRUE(statuses(7).empty()); // 不猜、不发回报
    EXPECT_EQ(ex.count("order"), 1);  // 也不重发
    send(Cmd::Query, request(7));
    ASSERT_TRUE(wait([&] { return statuses(7) == Statuses{New}; }));

    // 已经成交完了才来查：补发成交和最终状态
    ex.fill(user, cloid_of(7), "0.0004");
    ex.fill(user, cloid_of(7), "0.0006");
    send(Cmd::Query, request(7));
    ASSERT_TRUE(wait([&] { return statuses(7).size() == 3; }));
    EXPECT_EQ(statuses(7), (Statuses{New, PartiallyFilled, Filled}));
    EXPECT_EQ(ex.count("order"), 1);
}

TEST_F(HyperliquidGateway, NotFoundOnlyAfterOrderCanNoLongerLand) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        return FakeExchange::Reply{.status = 502, .body = "bad gateway"};
    };
    send(Cmd::New, request(7, OrderKind::Ioc));
    ASSERT_TRUE(wait([&] { return logged("结果不明 7"); }));
    const std::int64_t expires = ex.actions.back()["expiresAfter"];
    ex.chain_ms = expires; // 交易所的时间还没过：可能还在路上，不能说没有
    ASSERT_TRUE(wait([&] { return sink.get<Bbo>().back().exch_ts == expires * 1'000'000; }));
    send(Cmd::Query, request(7));
    ASSERT_TRUE(wait_asked("orderStatus", 2));
    EXPECT_TRUE(sink.get<NotFound>().empty());
    ex.chain_ms = expires + 2'001;
    ASSERT_TRUE(wait([&] { return !sink.get<NotFound>().empty(); }));
    const auto n = sink.get<NotFound>()[0];
    EXPECT_EQ(n.cl_id, 7u);
    EXPECT_EQ(n.account_id, 1u);
    EXPECT_EQ(n.instrument_id, kBtc);
    EXPECT_TRUE(statuses(7).empty());
    EXPECT_EQ(ex.count("order"), 1);
}

// 上一次运行留下的单：网关没见过，查得到就把成交和结果都补出来。
// 查单的命令只保证有编号和品种，委托多少要看交易所的回答。
TEST_F(HyperliquidGateway, QueryOrderFromPreviousRun) {
    Config c = config();
    ex.push_updates = false;
    auto old_fill = [&](std::uint64_t id) {
        ex.fill(user, cloid_of(id), "0.0002");
        ex.users[user].fills.back()["time"] = now_ms() - 50'000;
    };
    exchange_order(3, now_ms() - 60'000);
    old_fill(3);
    old_fill(3);
    ex.finish(user, ex.users[user].orders.back(), "canceled");
    exchange_order(4, now_ms() - 60'000, true); // 只减仓，成交 0.0002，又被缩掉 0.0003
    old_fill(4);
    ex.users[user].orders.back()["order"]["sz"] = "0.0005";
    ex.finish(user, ex.users[user].orders.back(), "reduceOnlyCanceled");
    exchange_order(5, now_ms() - 60'000); // 还挂着
    ex.push_updates = true;
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    ASSERT_TRUE(settle());
    EXPECT_TRUE(statuses(3).empty()); // 启动之前的成交不主动报
    auto query = [&](std::uint64_t id) { send(Cmd::Query, {.cl_id = id, .instrument_id = kBtc}); };
    query(3);
    query(4);
    ASSERT_TRUE(wait_status(3, Canceled));
    EXPECT_EQ(statuses(3), (Statuses{PartiallyFilled, PartiallyFilled, Canceled}));
    EXPECT_EQ(reports(3)[0].fill_qty, 20);
    ASSERT_TRUE(wait_canceled_while_chain_moves(4));
    EXPECT_EQ(statuses(4), (Statuses{PartiallyFilled, Canceled}));

    // 还没查到委托多少的时候，成交的推送先来了
    std::int64_t filled_ms = 0;
    ex.hold = [&](const json& q) {
        if (q["type"] != "orderStatus")
            return false;
        if (filled_ms == 0) {
            filled_ms = now_ms();
            ex.fill(user, cloid_of(5), "0.0004");
        }
        return now_ms() - filled_ms < 100; // 压住回答，让推送一定先到
    };
    query(5);
    ASSERT_TRUE(wait_status(5, PartiallyFilled));
    ex.fill(user, cloid_of(5), "0.0006");
    ASSERT_TRUE(wait_status(5, Filled));
    EXPECT_EQ(statuses(5), (Statuses{New, PartiallyFilled, Filled}));
    query(6);
    ASSERT_TRUE(wait([&] { return sink.get<NotFound>().size() == 1; }));
}

// ---- 断线和重复 ----

TEST_F(HyperliquidGateway, DuplicateFillsAreReportedOnce) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    ex.fill(user, cloid_of(7), "0.0004");
    ASSERT_TRUE(wait_status(7, PartiallyFilled));
    ex.push_fills(user, json::array({ex.users[user].fills.back()}));
    ex.push_fills(user, json::array({ex.users[user].fills.back()}), true);
    ex.push("orderUpdates", user, json::array({*ex.order(user, cloid_of(7))}));
    ex.drop("userFills", user); // 重连后又会收到一次快照，REST 也会再拉一次
    ASSERT_TRUE(wait([&] { return venue_state() == State::Unavailable; }));
    ASSERT_TRUE(wait_ok());
    ASSERT_TRUE(settle());
    EXPECT_EQ(statuses(7), (Statuses{New, PartiallyFilled}));
}

TEST_F(HyperliquidGateway, FillsDuringDisconnectAreRecovered) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7, OrderKind::PostOnly, 4'000));
    send(Cmd::New, request(8));
    ASSERT_TRUE(wait_status(7, New));
    ASSERT_TRUE(wait_status(8, New));
    ex.drop("userFills", user);
    ex.push_updates = false;
    // 40 笔，比订阅快照里给的 30 笔多：只靠快照就会漏
    for (int i = 0; i < 40; ++i)
        ex.fill(user, cloid_of(7), "0.001");
    ex.finish(user, *ex.order(user, cloid_of(8)), "marginCanceled");
    ex.push_updates = true;
    ASSERT_TRUE(wait_status(7, Filled));
    EXPECT_EQ(statuses(7).size(), 41u);
    ASSERT_TRUE(wait_status(8, Canceled));
    EXPECT_EQ(reports(8).back().reason, RejectReason::InsufficientFunds);
}

// 没有挂着的单，所以没有别的查询顺带把它们补回来。
// 成交的时间比发现断线早：连接死了要过一会儿才知道，所以补的时候要往前多要一段
TEST_F(HyperliquidGateway, ManualFillsDuringDisconnectAreRecovered) {
    start(config());
    ASSERT_TRUE(wait_ok());
    const std::int64_t t0 = now_ms();
    ASSERT_TRUE(wait([&] { return now_ms() > t0 + 500; })); // 这期间网关以为推送是好的
    ex.drop("userFills", user);
    for (int i = 1; i <= 40; ++i)
        ex.users[user].fills.push_back({{"coin", "BTC"},
                                        {"px", "46000.0"},
                                        {"sz", "0.1"},
                                        {"side", "A"},
                                        {"time", t0},
                                        {"oid", 9},
                                        {"crossed", true},
                                        {"fee", "0.01"},
                                        {"tid", i},
                                        {"feeToken", "USDC"}});
    ASSERT_TRUE(wait([&] { return reports(0).size() == 40; }));
}

TEST_F(HyperliquidGateway, ManualTradeHasNoClId) {
    start(config());
    ASSERT_TRUE(wait_ok());
    json f{{"coin", "ETH"},    {"px", "1500.5"},    {"sz", "0.1"},     {"side", "A"},
           {"time", now_ms()}, {"oid", 9},          {"crossed", true}, {"fee", "-0.01"},
           {"tid", 1},         {"feeToken", "USDC"}};
    ex.push_fills(user, json::array({f}));
    ASSERT_TRUE(wait([&] { return !reports(0).empty(); }));
    // 没有配置 ETH：编号的最高位是 1，core 会当成来历不明的持仓
    EXPECT_EQ(reports(0)[0].instrument_id, 0x80000001u);
    EXPECT_EQ(reports(0)[0].fee, -1'000'000);
    f["coin"] = "xyz:NVDA"; // 别的交易区，不归我们管
    f["tid"] = 2;
    ex.push_fills(user, json::array({f}));
    ASSERT_TRUE(settle());
    EXPECT_EQ(reports(0).size(), 1u);
}

TEST_F(HyperliquidGateway, UnreadablePrivateFrameTriggersResync) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    ex.push_updates = false;
    ex.fill(user, cloid_of(7), "0.001");
    ex.push_updates = true;
    ex.push_raw("userFills", user, R"({"channel":"userFills","data":{"fills":[{"coin":"BTC"}]}})");
    ASSERT_TRUE(wait_status(7, Filled));
    ASSERT_TRUE(wait_ok());
}

// 手工设的仓位止盈止损：数量是 0，状态多一种 triggered（字段照 12-24 主网公开账户的历史订单）。
// 不归我们管，不能因为它把整帧丢掉，更不能让场所停下来
TEST_F(HyperliquidGateway, ForeignTriggerOrdersAreIgnored) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    const json stop{{"order",
                     {{"coin", "BTC"},
                      {"side", "A"},
                      {"limitPx", "46000.0"},
                      {"sz", "0.0"},
                      {"oid", 9},
                      {"timestamp", now_ms()},
                      {"origSz", "0.0"},
                      {"cloid", nullptr}}},
                    {"status", "triggered"},
                    {"statusTimestamp", now_ms()}};
    json ours = *ex.order(user, cloid_of(7));
    ours["status"] = "canceled";
    const auto before = venue_reports();
    ex.push("orderUpdates", user, json::array({stop, ours}));
    ASSERT_TRUE(wait_status(7, Canceled)); // 同一帧里我们自己的照常处理
    EXPECT_EQ(venue_reports(), before);
    EXPECT_EQ(metric("parse_errors_total"), 0);
}

// 断线期间的成交还没补完：不知道持仓对不对，不接新单
TEST_F(HyperliquidGateway, NewOrdersAreRejectedUntilResynced) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.hold = [](const json& q) { return q["type"] == "userFillsByTime"; };
    const int before = ex.server.accepted();
    ex.drop("userFills", user);
    ASSERT_TRUE(wait([&] { return venue_state() == State::Unavailable; }));
    ASSERT_TRUE(wait([&] {
        return ex.server.accepted() > before && ex.subscribed("userFills", user) == 1 &&
               ex.subscribed("orderUpdates", user) == 1;
    }));
    send(Cmd::New, request(1, OrderKind::Ioc));
    ASSERT_TRUE(wait_status(1, Rejected));
    EXPECT_EQ(ex.count("order"), 0);
    ex.hold = {};
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(2, OrderKind::Ioc));
    ASSERT_TRUE(wait_status(2, Filled));
}

// ---- 快照和全撤 ----

// 等回答的时候又来了一次新的请求：旧的那份不能拿去顶替，新的编号一定要有回答
TEST_F(HyperliquidGateway, NewerSnapshotRequestIsAnswered) {
    start(config());
    ASSERT_TRUE(wait_ok());
    int seen = 0;
    ex.hold = [&](const json& q) {
        if (q["type"] != "clearinghouseState")
            return false;
        if (++seen == 1)
            send(Cmd::Snapshot, {.cl_id = 42});
        return seen < 50;
    };
    send(Cmd::Snapshot, {.cl_id = 41});
    ASSERT_TRUE(wait([&] {
        const auto a = sink.get<AccountState>();
        return !a.empty() && a.back().snapshot_id == 42;
    }));
    EXPECT_EQ(sink.get<AccountState>().size(), 1u);
}

// 逐仓的维持保证金不在账户的数字里，照常给快照风控会算错
TEST_F(HyperliquidGateway, IsolatedPositionBlocksSnapshotAndStart) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.users[user].positions = json::array({position("SOL", "3.5", "0.5", "isolated")});
    send(Cmd::Snapshot, {.cl_id = 42});
    ASSERT_TRUE(wait([&] { return logged("SOL 的持仓是逐仓"); }));
    EXPECT_TRUE(sink.get<AccountState>().empty());
    ex.users[user].positions.clear(); // 人平掉了
    ASSERT_TRUE(wait([&] { return !sink.get<AccountState>().empty(); }));

    gw->stop();
    sink.clear();
    log_text.clear();
    ex.users[user].positions = json::array({position("SOL", "3.5", "0.5", "isolated")});
    start(config());
    ASSERT_TRUE(wait([&] { return logged("SOL 的持仓是逐仓"); }));
    EXPECT_EQ(venue_state(), State::Unavailable);
    ex.users[user].positions.clear();
    ASSERT_TRUE(wait_ok());
}

// 全撤的时候有一张单还在路上：列挂单时看不见，落到簿上之后也要撤掉
TEST_F(HyperliquidGateway, CancelAllCatchesOrderStillInFlight) {
    start(config());
    ASSERT_TRUE(wait_ok());
    int lists = 0;
    bool sent = false;
    ex.hold = [&](const json& q) {
        if (q["type"] == "openOrders")
            ++lists;
        if (q["type"] != "order")
            return false;
        if (!std::exchange(sent, true))
            send(Cmd::CancelAll, {});
        return lists == 0;
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ((*ex.order(user, cloid_of(7)))["status"], "canceled");
}

// 没有失败，只是慢：core 等 2 秒没动静会以为撤完了，所以先报不可用
TEST_F(HyperliquidGateway, SlowCancelAllReportsUnavailable) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    ex.hold = [&](const json& q) { return q["type"] == "openOrders"; };
    send(Cmd::CancelAll, {});
    ASSERT_TRUE(wait([&] { return venue_state() == State::Unavailable; }));
    EXPECT_FALSE(logged("全撤没成功")); // 是因为慢，不是等到超时失败才报的
    EXPECT_EQ(statuses(7), Statuses{New});
    ex.hold = {};
    ASSERT_TRUE(wait_status(7, Canceled));
    ASSERT_TRUE(wait_ok());
}

TEST_F(HyperliquidGateway, SnapshotKeepsRequestIdAndRetries) {
    Config c = config();
    ex.users[user].positions =
        json::array({position("BTC", "-0.01", "-1.25"), position("SOL", "3.0", "0.5")});
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    int tries = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "clearinghouseState" && ++tries == 1)
            return FakeExchange::Reply{.status = 500};
        return {};
    };
    send(Cmd::Snapshot, {.cl_id = 42});
    ASSERT_TRUE(wait([&] { return sink.get<PositionState>().size() == 2; }));
    const auto a = sink.get<AccountState>();
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].snapshot_id, 42);
    EXPECT_EQ(a[0].n_positions, 2u);
    EXPECT_EQ(a[0].equity, 100'050'000'000);
    EXPECT_EQ(a[0].wallet, 100'125'000'000); // 权益 1000.5 − 未实现盈亏 (−1.25 + 0.5)
    EXPECT_EQ(a[0].maint_margin, 325'000'000);
    const auto p = sink.get<PositionState>();
    EXPECT_EQ(p[0].snapshot_id, 42);
    EXPECT_EQ(p[0].instrument_id, kBtc);
    EXPECT_EQ(p[0].position, -1'000);
    EXPECT_EQ(p[0].entry_price, 460'001); // 46000.12345678 四舍五入到 1 位小数
    EXPECT_EQ(p[0].liq_price, 310'006);
    EXPECT_EQ(p[1].instrument_id, 0x80000002u); // 没配置的品种也要让 core 看见
}

TEST_F(HyperliquidGateway, CancelAllRetriesAndReportsUnavailable) {
    start(config());
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    send(Cmd::New, request(8));
    ASSERT_TRUE(wait_status(7, New));
    ASSERT_TRUE(wait_status(8, New));
    int tries = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] == "cancel" && ++tries <= 2)
            return FakeExchange::Reply{.status = 500};
        return {};
    };
    const std::size_t before = sink.get<MdStatus>().size();
    send(Cmd::CancelAll, {});
    ASSERT_TRUE(wait_status(7, Canceled));
    ASSERT_TRUE(wait_status(8, Canceled));
    ASSERT_TRUE(wait_ok());
    EXPECT_EQ(tries, 3);
    const auto all = sink.get<MdStatus>();
    EXPECT_TRUE(std::any_of(
        all.begin() + static_cast<std::ptrdiff_t>(before), all.end(),
        [](const MdStatus& s) { return s.instrument_id == 0 && s.state == State::Unavailable; }));
}

// ---- 死人开关 ----

TEST_F(HyperliquidGateway, NoDeadManNoRestingOrders) {
    for (const bool allow : {false, true}) {
        Config c = config();
        c.allow_without_dead_man = allow;
        ex.hook = [](const json& q) -> std::optional<FakeExchange::Reply> {
            if (q["type"] != "scheduleCancel")
                return {};
            return FakeExchange::Reply{
                .body = R"({"status":"err","response":"Cannot set scheduled cancel time until )"
                        R"(enough volume traded"})"};
        };
        const std::uint64_t id = allow ? 10 : 20;
        if (gw)
            gw->stop();
        sink.clear();
        start(std::move(c));
        ASSERT_TRUE(wait_ok());
        send(Cmd::New, request(id));
        send(Cmd::New, request(id + 1, OrderKind::Ioc));
        ASSERT_TRUE(wait_status(id, allow ? New : Rejected));
        ASSERT_TRUE(wait_status(id + 1, Filled)); // 吃单不受影响
        EXPECT_TRUE(logged("enough volume traded"));
    }
}

// 一次限频之类的失败，不等于交易所不让设：不能因此以后都没有死人开关
TEST_F(HyperliquidGateway, TemporaryDeadManFailureIsNotAWaiver) {
    Config c = config();
    c.allow_without_dead_man = true;
    int tries = 0;
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "scheduleCancel" || ++tries > 2)
            return {};
        if (tries == 1)
            return FakeExchange::Reply{.status = 422, .body = "try again"};
        return FakeExchange::Reply{.body = R"({"status":"err","response":"Invalid nonce"})"};
    };
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    for (const std::uint64_t id : {1, 2}) {
        send(Cmd::New, request(id));
        ASSERT_TRUE(wait_status(id, Rejected));
    }
    send(Cmd::New, request(3));
    ASSERT_TRUE(wait_status(3, New));
    EXPECT_EQ(tries, 3);
    EXPECT_EQ(metric("accounts_without_dead_man"), 0);
}

// ---- 多账户 ----

TEST_F(HyperliquidGateway, AccountsAreIsolated) {
    start(config(2));
    ASSERT_TRUE(wait_ok());
    const std::string other = evm::to_hex(test_address(2).bytes);
    send(Cmd::New, request(7), 1);
    send(Cmd::New, request(7), 2); // 两个账户碰巧用了同一个编号
    ASSERT_TRUE(wait_status(7, New, 1));
    ASSERT_TRUE(wait_status(7, New, 2));
    ex.fill(other, cloid_of(7), "0.001");
    ASSERT_TRUE(wait_status(7, Filled, 2));
    send(Cmd::CancelAll, {}, 1);
    ASSERT_TRUE(wait_status(7, Canceled, 1));
    ASSERT_TRUE(settle(1));
    ASSERT_TRUE(settle(2));
    EXPECT_EQ(statuses(7, 1), (Statuses{New, Canceled}));
    EXPECT_EQ(statuses(7, 2), (Statuses{New, Filled}));
    std::set<std::string> signers;
    for (const auto& a : ex.actions)
        signers.insert(a["user"].get<std::string>());
    EXPECT_EQ(signers, (std::set<std::string>{user, other}));
}

TEST_F(HyperliquidGateway, SubAccountSignsForVault) {
    Config c = config();
    const auto sub = test_address(9);
    const std::string name = evm::to_hex(sub.bytes);
    c.accounts[0].sub_account = sub;
    ex.users[name];
    ex.subs[name] = user;
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, New));
    EXPECT_EQ(ex.actions.back()["user"], name);
    EXPECT_EQ(ex.users[name].orders.size(), 1u);
}

} // namespace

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

constexpr std::int64_t kMinuteMs = 60'000;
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
    bool bbo_flowing() { // 每等一会儿推一次，网关才知道交易所的时间
        if (now_ms() - last_bbo_ > 20) {
            last_bbo_ = now_ms();
            ex.bbo();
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
    ex.push("candle", "BTC", ex.candle("BTC", minute()));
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
    std::string metrics;
    gw->write_metrics(metrics);
    EXPECT_NE(
        metrics.find("quant_gateway_reconnects_total{venue=\"hyperliquid\",stream=\"market\"} "),
        std::string::npos);
    EXPECT_EQ(metrics.find("stream=\"market\"} 0\n"), std::string::npos);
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
        return FakeExchange::Reply{.body = json::array({a, b}).dump()};
    };
    ex.chain_ms = minute() + kMinuteMs + 1'500;
    ASSERT_TRUE(wait([&] { return sink.get<Kline>().size() == before + 1; }));
    ASSERT_TRUE(wait([&] { return logged("不一样"); }));
    std::string metrics;
    gw->write_metrics(metrics);
    EXPECT_NE(metrics.find("quant_gateway_bar_conflicts_total{venue=\"hyperliquid\"} 1\n"),
              std::string::npos);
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
    ASSERT_TRUE(wait([&] { return !sink.get<Funding>().empty(); }));
    const auto predicted = sink.get<Funding>().back();
    EXPECT_EQ(predicted.settled, 0u);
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

    std::string metrics;
    gw->write_metrics(metrics);
    EXPECT_NE(
        metrics.find("quant_gateway_command_to_wire_seconds_count{venue=\"hyperliquid\"} 1\n"),
        std::string::npos);
    EXPECT_NE(
        metrics.find("quant_gateway_order_round_trip_seconds_count{venue=\"hyperliquid\"} 1\n"),
        std::string::npos);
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
        const std::string cloid = q["orders"][0]["c"];
        ex.users[user].orders.push_back({{"order",
                                          {{"coin", "BTC"},
                                           {"side", "B"},
                                           {"limitPx", "46367.0"},
                                           {"sz", "0.001"},
                                           {"oid", 77},
                                           {"timestamp", now_ms()},
                                           {"origSz", "0.001"},
                                           {"cloid", cloid}}},
                                         {"status", "open"},
                                         {"statusTimestamp", now_ms()}});
        ex.fill(user, cloid, "0.0003", false);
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
    ex.hold_order = [&] {
        if (++asked == 1)
            send(Cmd::Cancel, request(7));
        return asked < 50; // 压得够久：撤单要是抢着发，会先到
    };
    send(Cmd::New, request(7));
    ASSERT_TRUE(wait_status(7, Canceled));
    EXPECT_EQ(statuses(7), (Statuses{New, Canceled}));
    EXPECT_EQ(ex.count("cancelByCloid"), 1);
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

// ---- 结果不明 ----

TEST_F(HyperliquidGateway, LostAnswerThenQueryFindsOrder) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.push_updates = false; // 推送也没来
    ex.hook = [&](const json& q) -> std::optional<FakeExchange::Reply> {
        if (q["type"] != "order")
            return {};
        ex.hook = {}; // 只这一次：单子受理了，但回答丢了
        const std::string cloid = q["orders"][0]["c"];
        ex.users[user].orders.push_back({{"order",
                                          {{"coin", "BTC"},
                                           {"side", "B"},
                                           {"limitPx", "46367.0"},
                                           {"sz", "0.001"},
                                           {"oid", 77},
                                           {"timestamp", now_ms()},
                                           {"origSz", "0.001"},
                                           {"cloid", cloid}}},
                                         {"status", "open"},
                                         {"statusTimestamp", now_ms()}});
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
    auto asked = [&] {
        return std::ranges::count_if(ex.infos,
                                     [](const json& q) { return q["type"] == "orderStatus"; });
    };
    ASSERT_TRUE(wait([&] { return asked() >= 2; }));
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

// 上一次运行留下的单：网关没见过，查得到就把成交和结果都补出来
TEST_F(HyperliquidGateway, QueryOrderFromPreviousRun) {
    Config c = config();
    ex.push_updates = false;
    ex.users[user].orders.push_back({{"order",
                                      {{"coin", "BTC"},
                                       {"side", "B"},
                                       {"limitPx", "46367.0"},
                                       {"sz", "0.001"},
                                       {"oid", 77},
                                       {"timestamp", now_ms() - 60'000},
                                       {"origSz", "0.001"},
                                       {"cloid", cloid_of(3)}}},
                                     {"status", "open"},
                                     {"statusTimestamp", now_ms()}});
    ex.fill(user, cloid_of(3), "0.0004");
    ex.users[user].fills.back()["time"] = now_ms() - 50'000;
    ex.finish(user, ex.users[user].orders.back(), "canceled");
    ex.push_updates = true;
    start(std::move(c));
    ASSERT_TRUE(wait_ok());
    ASSERT_TRUE(settle());
    EXPECT_TRUE(statuses(3).empty()); // 启动之前的成交不主动报
    send(Cmd::Query, request(3));
    ASSERT_TRUE(wait_status(3, Canceled));
    EXPECT_EQ(statuses(3), (Statuses{PartiallyFilled, Canceled}));
    send(Cmd::Query, request(4));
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
    ex.push_fills(user, {ex.users[user].fills.back()});
    ex.push_fills(user, {ex.users[user].fills.back()}, true);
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

// 没有挂着的单，所以没有别的查询顺带把它们补回来
TEST_F(HyperliquidGateway, ManualFillsDuringDisconnectAreRecovered) {
    start(config());
    ASSERT_TRUE(wait_ok());
    ex.drop("userFills", user);
    for (int i = 1; i <= 40; ++i)
        ex.users[user].fills.push_back({{"coin", "BTC"},
                                        {"px", "46000.0"},
                                        {"sz", "0.1"},
                                        {"side", "A"},
                                        {"time", now_ms()},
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
    ex.push_fills(user, {f});
    ASSERT_TRUE(wait([&] { return !reports(0).empty(); }));
    // 没有配置 ETH：编号的最高位是 1，core 会当成来历不明的持仓
    EXPECT_EQ(reports(0)[0].instrument_id, 0x80000001u);
    EXPECT_EQ(reports(0)[0].fee, -1'000'000);
    f["coin"] = "xyz:NVDA"; // 别的交易区，不归我们管
    f["tid"] = 2;
    ex.push_fills(user, {f});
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

// ---- 快照和全撤 ----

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

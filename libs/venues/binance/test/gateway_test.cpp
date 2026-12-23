#include "quant/venues/binance/gateway.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>

#include "fake_exchange.hpp"

using namespace quant;
using namespace quant::venues::binance;
using namespace std::chrono_literals;
namespace asio = boost::asio;
using core::GatewayCmd;
using core::MdStatus;
using core::OrderKind;
using core::OrderStatus;
using core::RejectReason;
using core::Side;
using nlohmann::json;
using test::btc;
using test::error;
using test::eth;
using test::kMin;
using test::Reply;
using test::Req;

namespace {

constexpr std::uint32_t kA = 11, kB = 22; // 账户号

// 网关跑在自己的线程上；它给的消息投回测试线程再存，测试里就不用加锁。
class BinanceGatewayTest : public testing::TestWithParam<Channel> {
protected:
    struct Sink : venues::EventSink {
        explicit Sink(BinanceGatewayTest& t) : test(t) {}
        void on_event(const core::Msg& m) override {
            asio::post(test.io, [this, m] { test.msgs.push_back(m); });
        }
        void on_raw(std::int64_t, std::uint32_t conn, std::span<const char> f) override {
            asio::post(test.io, [this, conn, s = std::string(f.begin(), f.end())] {
                test.raw.emplace_back(conn, s);
            });
        }
        BinanceGatewayTest& test;
    };

    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work{io.get_executor()};
    test::FakeExchange ex{io};
    std::vector<core::Msg> msgs;
    std::vector<std::pair<std::uint32_t, std::string>> raw;
    Sink sink{*this};
    Config cfg;
    std::unique_ptr<venues::Gateway> gw;
    std::int64_t minute = core::utc_now_ns() / kMin * kMin; // 测试开始的这一分钟

    void SetUp() override {
        cfg.market.instruments = {btc(), eth()};
        cfg.rest = cfg.stream = cfg.ws_api = ex.endpoint();
        testing::internal::CaptureStderr();
    }
    // 不管测的是什么，日志里都不能有凭证和 listenKey。
    void TearDown() override {
        if (gw)
            gw->stop();
        const std::string log = testing::internal::GetCapturedStderr();
        for (const auto& u : ex.users)
            for (const auto& s :
                 {u.key, u.secret, std::string("listenKey0x"), std::string("signature=")})
                EXPECT_EQ(log.find(s), std::string::npos) << log;
        if (HasFailure())
            std::fputs(log.c_str(), stderr);
    }

    void account(std::uint32_t id) {
        const auto& u = ex.users[cfg.accounts.size()];
        cfg.accounts.push_back({.account_id = id, .credentials = {u.key, u.secret}, .leverage = 5});
    }
    void start() {
        cfg.channel = GetParam();
        gw = make_gateway(cfg);
        gw->start(sink);
    }
    // 开一个账户，等到场所报通。
    void trade() {
        account(kA);
        start();
        ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    }

    template <class Pred>
    [[nodiscard]] bool run_until(Pred pred, std::chrono::seconds limit = 15s) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!pred())
            if (io.run_one_until(deadline) == 0)
                return pred();
        return true;
    }
    // 往网关的线程上投一个空函数再等它回来：之前投的命令都处理过了，发出来的消息也都到了。
    void settle() {
        bool back = false;
        gw->post([&] { asio::post(io, [&] { back = true; }); });
        ASSERT_TRUE(run_until([&] { return back; }));
    }

    template <class T> std::vector<T> all() const {
        std::vector<T> out;
        for (const auto& m : msgs)
            if (const T* p = std::get_if<T>(&m))
                out.push_back(*p);
        return out;
    }
    std::optional<MdStatus::State> state(std::uint32_t instrument = 0) const {
        std::optional<MdStatus::State> s;
        for (const auto& m : all<MdStatus>())
            if (m.instrument_id == instrument)
                s = m.state;
        return s;
    }
    std::vector<core::ExecReport> reports(std::uint64_t cl_id, std::uint32_t acc = kA) const {
        std::vector<core::ExecReport> out;
        for (const auto& e : all<core::Exec>())
            if (e.report.cl_id == cl_id && e.account_id == acc)
                out.push_back(e.report);
        return out;
    }
    std::vector<OrderStatus> statuses(std::uint64_t cl_id, std::uint32_t acc = kA) const {
        std::vector<OrderStatus> out;
        for (const auto& r : reports(cl_id, acc))
            out.push_back(r.status);
        return out;
    }
    [[nodiscard]] bool wait_reports(std::uint64_t cl_id, std::size_t n, std::uint32_t acc = kA) {
        return run_until([&] { return reports(cl_id, acc).size() >= n; });
    }
    std::string metrics() const {
        std::string out;
        gw->write_metrics(out);
        return out;
    }

    static core::OrderRequest order(std::uint64_t id, OrderKind kind = OrderKind::PostOnly) {
        return {.cl_id = id,
                .instrument_id = 1,
                .side = Side::Buy,
                .kind = kind,
                .price = 100'000,
                .qty = 10};
    }
    void send(GatewayCmd::Kind kind, core::OrderRequest o, std::uint32_t acc = kA) {
        gw->send({.sent_ns = 1, .kind = kind, .account_id = acc, .order = o});
    }
    void place(std::uint64_t id, OrderKind kind = OrderKind::PostOnly, std::uint32_t acc = kA) {
        send(GatewayCmd::Kind::New, order(id, kind), acc);
    }
    void cancel(std::uint64_t id) {
        send(GatewayCmd::Kind::Cancel, {.cl_id = id, .instrument_id = 1});
    }
    void query(std::uint64_t id) { send(GatewayCmd::Kind::Query, order(id)); }

    // K 线必须从 from 开始一分钟一根，内容和交易所的一样。
    std::vector<core::Kline> bars(std::uint32_t id) const {
        std::vector<core::Kline> out;
        for (const auto& k : all<core::Kline>())
            if (k.instrument_id == id)
                out.push_back(k);
        return out;
    }
    void expect_bars(std::uint32_t id, std::int64_t from) const {
        for (const auto& k : bars(id)) {
            const auto want = test::FakeExchange::bar(id, from);
            EXPECT_EQ(k.open_time_ns, from);
            EXPECT_EQ(k.open, want.open);
            EXPECT_EQ(k.high, want.high);
            EXPECT_EQ(k.low, want.low);
            EXPECT_EQ(k.close, want.close);
            EXPECT_EQ(k.volume, want.volume);
            from += kMin;
        }
    }
    [[nodiscard]] bool wait_bar(std::uint32_t id, std::int64_t open) {
        return run_until([&] { return !bars(id).empty() && bars(id).back().open_time_ns >= open; });
    }
};

using S = OrderStatus;
using List = std::vector<OrderStatus>;

} // namespace

const auto kChannelName = [](const testing::TestParamInfo<Channel>& p) {
    return std::string(p.param == Channel::Rest ? "Rest" : "WsApi");
};
INSTANTIATE_TEST_SUITE_P(Channels, BinanceGatewayTest,
                         testing::Values(Channel::Rest, Channel::WsApi), kChannelName);
// 和下单通道没关系的，只跑一遍。
using BinanceGatewayOnce = BinanceGatewayTest;
INSTANTIATE_TEST_SUITE_P(Once, BinanceGatewayOnce, testing::Values(Channel::Rest), kChannelName);

// ---- 行情 ----

TEST_P(BinanceGatewayOnce, BackfillJoinsLiveWithoutGapOrRepeat) {
    // 2500 根要分三次取；没有账户也能只跑行情
    const std::int64_t from = minute - 2500 * kMin;
    cfg.market.bars_from_ns = from;
    cfg.market.raw = true;
    start();
    ASSERT_TRUE(wait_bar(1, minute - 2 * kMin));
    ASSERT_TRUE(wait_bar(2, minute - 2 * kMin));
    ASSERT_TRUE(
        run_until([&] { return ex.streams("/market") == 1 && ex.streams("/public") == 1; }));
    EXPECT_EQ(bars(1).front().backfill, 1u);
    EXPECT_EQ(state(), MdStatus::State::Ok);
    // 推送里有已经补过的、有重复的、有没收盘的，还跳过了一根
    ex.push_bar(1, minute - 2 * kMin);
    ex.push_bar(1, minute, false);
    ex.push_bar(1, minute + 2 * kMin);
    ex.push_bar(1, minute + 2 * kMin);
    ASSERT_TRUE(wait_bar(1, minute + 2 * kMin));
    ex.push_bar(1, minute + 3 * kMin);
    ASSERT_TRUE(wait_bar(1, minute + 3 * kMin));
    expect_bars(1, from);
    expect_bars(2, from);
    EXPECT_EQ(bars(1).back().backfill, 0u);
    EXPECT_FALSE(raw.empty());
    EXPECT_NE(metrics().find(R"(quant_gateway_bar_conflicts_total{venue="binance_um"} 0)"),
              std::string::npos);
}

TEST_P(BinanceGatewayOnce, MarketReconnectFillsTheGap) {
    cfg.market.bars_from_ns = minute - 3 * kMin;
    start();
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    ASSERT_TRUE(wait_bar(1, minute - 2 * kMin));
    ex.kill("/market");
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Unavailable; }));
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    ex.push_bar(1, minute + 4 * kMin); // 断开期间隔过去好几根
    ASSERT_TRUE(wait_bar(1, minute + 4 * kMin));
    expect_bars(1, minute - 3 * kMin);
    EXPECT_NE(
        metrics().find(R"(quant_gateway_reconnects_total{venue="binance_um",stream="market"} 1)"),
        std::string::npos);
}

TEST_P(BinanceGatewayOnce, MissingMinutesAndLateListing) {
    const std::int64_t listed = minute - 20 * kMin;
    ex.listed_from = listed;
    ex.bar_holes = {listed + 5 * kMin, listed + 6 * kMin};
    cfg.market.bars_from_ns = minute - 50 * kMin;
    start();
    ASSERT_TRUE(wait_bar(1, minute - 2 * kMin));
    const auto list = bars(1);
    EXPECT_EQ(list[0].open_time_ns, listed); // 上市前的不编
    for (std::size_t i = 1; i < list.size(); ++i)
        EXPECT_EQ(list[i].open_time_ns, list[i - 1].open_time_ns + kMin);
    for (const std::size_t i : {5u, 6u}) { // 交易所停机的两分钟补平的
        EXPECT_EQ(list[i].open, list[4].close);
        EXPECT_EQ(list[i].high, list[4].close);
        EXPECT_EQ(list[i].low, list[4].close);
        EXPECT_EQ(list[i].volume, 0);
    }
}

TEST_P(BinanceGatewayOnce, QuotesAndBadFrames) {
    start();
    ASSERT_TRUE(run_until([&] { return ex.streams("/public") == 1; }));
    const std::int64_t now = ex.now_ms();
    ex.push_bbo("BTCUSDT", "1000.10", "1000.20", now);
    ex.push_bbo("BTCUSDT", "1000.20", "1000.10", now + 1); // 交叉，丢掉
    ex.push("/public", "not json");
    ex.push_bbo("BTCUSDT", "900.00", "900.10", now - 5); // 换连接时慢的那条，不往回走
    ex.push_bbo("BTCUSDT", "1000.30", "1000.40", now + 2);
    ASSERT_TRUE(run_until([&] { return all<core::Bbo>().size() >= 2; }));
    settle();
    const auto quotes = all<core::Bbo>();
    ASSERT_EQ(quotes.size(), 2u);
    EXPECT_EQ(quotes[0].bid, 100'010);
    EXPECT_EQ(quotes[1].bid, 100'030);
    EXPECT_EQ(state(1), MdStatus::State::Ok);
    EXPECT_NE(metrics().find(R"(quant_gateway_bad_frames_total{venue="binance_um"} 2)"),
              std::string::npos);
}

TEST_P(BinanceGatewayOnce, FundingSettlementUsesOfficialRate) {
    start();
    ASSERT_TRUE(run_until([&] { return ex.streams("/market") == 1; }));
    const std::int64_t t0 = minute / 1'000'000, t1 = t0 + 8 * 3'600'000;
    ex.push_mark("BTCUSDT", t0 - 1000, t0);
    ex.push_mark("BTCUSDT", t0 + 200, t1); // 「下次」跳了：刚结算
    // 头两次还查不到
    ASSERT_TRUE(run_until([&] { return ex.count("GET", "/fapi/v1/fundingRate") == 1; }));
    ex.funding.push_back({{"symbol", "BTCUSDT"},
                          {"fundingTime", t0 + 3},
                          {"fundingRate", "0.00023000"},
                          {"markPrice", "1001.23456789"}});
    const auto settled = [&] {
        std::vector<core::Funding> out;
        for (const auto& f : all<core::Funding>())
            if (f.settled)
                out.push_back(f);
        return out;
    };
    ASSERT_TRUE(run_until([&] { return !settled().empty(); }));
    ex.push_mark("BTCUSDT", t0 + 1200, t1);
    ASSERT_TRUE(run_until([&] { return all<core::Funding>().size() == 4; }));
    ASSERT_EQ(settled().size(), 1u);
    const auto f = settled()[0];
    EXPECT_EQ(f.next_ns, minute);
    EXPECT_EQ(f.rate, 23'000);
    EXPECT_EQ(f.mark, 100'123);
    EXPECT_EQ(f.instrument_id, 1u);
}

// ---- 下单，两条通道各跑一遍 ----

TEST_P(BinanceGatewayTest, OrderToPartialAndFullFill) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    auto& o = ex.find("q1");
    ex.fill(o, 4);
    ex.push_order(o, "TRADE", &ex.trades.back()); // 同一条推两遍
    ex.fill(o, 6);
    ex.push_order(o, "TRADE", &ex.trades.back());
    ASSERT_TRUE(wait_reports(1, 3));
    settle();
    EXPECT_EQ(statuses(1), (List{S::New, S::PartiallyFilled, S::Filled}));
    const auto r = reports(1);
    EXPECT_EQ(r[1].fill_qty, 4);
    EXPECT_EQ(r[1].fill_price, 100'000);
    EXPECT_EQ(r[1].fee, 1'230'000);
    EXPECT_TRUE(r[1].is_maker);
    EXPECT_EQ(r[1].side, Side::Buy);
    EXPECT_EQ(r[2].fill_qty, 6);

    place(2, OrderKind::Ioc);
    ASSERT_TRUE(run_until([&] { return !statuses(2).empty() && statuses(2).back() == S::Filled; }));
    ex.ioc_fills = false;
    place(3, OrderKind::Ioc);
    ASSERT_TRUE(
        run_until([&] { return !statuses(3).empty() && statuses(3).back() == S::Canceled; }));
    // 下单走的是配置的那条通道
    for (const Req& req : ex.log)
        if (req.path == "/fapi/v1/order" && req.method == "POST") {
            EXPECT_EQ(req.ws, GetParam() == Channel::WsApi);
        }
    EXPECT_NE(metrics().find("quant_gateway_order_rtt_seconds_count"), std::string::npos);
}

TEST_P(BinanceGatewayTest, CancelReportsOnce) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    cancel(1);
    ASSERT_TRUE(wait_reports(1, 2));
    ex.push_order(ex.find("q1"), "CANCELED");
    cancel(1); // 已经撤了又撤：告诉 core 没有这张活着的单
    ASSERT_TRUE(wait_reports(1, 3));
    settle();
    EXPECT_EQ(statuses(1), (List{S::New, S::Canceled, S::Rejected}));
    EXPECT_EQ(reports(1)[2].reason, RejectReason::UnknownOrder);
}

// 撤单到的时候已经成交了，而且成交的推送丢了。
TEST_P(BinanceGatewayTest, CancelLosesRaceToFill) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.mute_user = true;
    ex.fill(ex.find("q1"), 3);
    ex.fill(ex.find("q1"), 7);
    cancel(1);
    ASSERT_TRUE(wait_reports(1, 3));
    settle();
    EXPECT_EQ(statuses(1), (List{S::New, S::PartiallyFilled, S::Filled}));
    // 推送这时才到，不能再算一遍
    ex.mute_user = false;
    ex.push_order(ex.find("q1"), "TRADE", &ex.trades.back());
    place(2);
    ASSERT_TRUE(wait_reports(2, 1));
    EXPECT_EQ(reports(1).size(), 3u);
}

// 部分成交之后撤掉，撤单的应答比成交的推送先到：成交必须先报。
TEST_P(BinanceGatewayTest, CancelAfterPartialFillReportsFillFirst) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.mute_user = true;
    ex.fill(ex.find("q1"), 4);
    cancel(1);
    ASSERT_TRUE(wait_reports(1, 3));
    EXPECT_EQ(statuses(1), (List{S::New, S::PartiallyFilled, S::Canceled}));
    EXPECT_EQ(reports(1)[1].fill_qty, 4);
}

TEST_P(BinanceGatewayTest, Rejections) {
    trade();
    int code = -5022;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return error(400, code);
        return std::nullopt;
    };
    std::uint64_t id = 0;
    for (const auto& [c, why] :
         std::vector<std::pair<int, RejectReason>>{{-5022, RejectReason::WouldCross},
                                                   {-2019, RejectReason::InsufficientFunds},
                                                   {-4014, RejectReason::BadPrice},
                                                   {-4164, RejectReason::BelowMinNotional},
                                                   {-9999, RejectReason::None}}) {
        code = c;
        place(++id);
        ASSERT_TRUE(wait_reports(id, 1));
        EXPECT_EQ(statuses(id), List{S::Rejected});
        EXPECT_EQ(reports(id)[0].reason, why);
    }
    const int sent = ex.placed();
    core::OrderRequest bad = order(100);
    bad.price += 1; // 不在 tick 上，本地就拒
    send(GatewayCmd::Kind::New, bad);
    bad = order(101);
    bad.instrument_id = 77;
    send(GatewayCmd::Kind::New, bad);
    ASSERT_TRUE(wait_reports(100, 1) && wait_reports(101, 1));
    EXPECT_EQ(reports(100)[0].reason, RejectReason::BadPrice);
    EXPECT_EQ(reports(101)[0].reason, RejectReason::UnknownInstrument);
    EXPECT_EQ(ex.placed(), sent);
    EXPECT_THROW(send(GatewayCmd::Kind::New, order(5), 999), std::invalid_argument);
}

// 单子进去了，应答没回来：不报、不重发，等 core 来查。
TEST_P(BinanceGatewayTest, UnknownResultThenQueryFindsIt) {
    trade();
    ex.mute_user = true;
    ex.after = [&](const Req& r) -> std::optional<Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return error(503, 0);
        return std::nullopt;
    };
    place(1);
    ASSERT_TRUE(run_until([&] {
        return metrics().find(R"(quant_gateway_unknown_orders_total{venue="binance_um"} 1)") !=
               std::string::npos;
    }));
    settle();
    EXPECT_TRUE(reports(1).empty());
    query(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.fill(ex.find("q1"), 10);
    query(1);
    ASSERT_TRUE(wait_reports(1, 2));
    EXPECT_EQ(statuses(1), (List{S::New, S::Filled}));
    query(1); // 成交不能再报一遍
    place(2);
    settle();
    EXPECT_EQ(reports(1).size(), 2u);
    EXPECT_EQ(std::count_if(ex.log.begin(), ex.log.end(),
                            [](const Req& r) { return r.get("newClientOrderId") == "q1"; }),
              1);
}

// 单子没进去：过了对方受理的期限（5 秒）才敢说没有。
TEST_P(BinanceGatewayTest, UnknownResultThenQueryFindsNothing) {
    trade();
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.method == "POST" && r.path == "/fapi/v1/order")
            return Reply{.drop = true};
        return std::nullopt;
    };
    const std::int64_t begin = core::mono_now_ns();
    place(1);
    ASSERT_TRUE(run_until([&] { return ex.placed() == 1; }));
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Unavailable; }));
    query(1);
    ASSERT_TRUE(run_until([&] { return !all<core::NotFound>().empty(); }));
    EXPECT_GE(core::mono_now_ns() - begin, 5'000'000'000);
    EXPECT_EQ(all<core::NotFound>()[0].cl_id, 1u);
    EXPECT_EQ(all<core::NotFound>()[0].account_id, kA);
    EXPECT_TRUE(reports(1).empty());
    EXPECT_EQ(ex.placed(), 1);
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
}

// 下单还在路上就来了撤单：等它有了结果再撤。
TEST_P(BinanceGatewayTest, CancelWhileOrderInFlight) {
    trade();
    place(1);
    cancel(1);
    ASSERT_TRUE(
        run_until([&] { return !statuses(1).empty() && statuses(1).back() == S::Canceled; }));
    settle();
    const List got = statuses(1);
    EXPECT_EQ(std::count(got.begin(), got.end(), S::Rejected), 0);
    EXPECT_TRUE(ex.orders.empty() || !ex.orders[0].open());
}

// ---- 用户数据流 ----

TEST_P(BinanceGatewayOnce, FillsWhileUserStreamDownAreRecovered) {
    trade();
    place(1);
    place(2);
    place(3);
    ASSERT_TRUE(wait_reports(1, 1) && wait_reports(2, 1) && wait_reports(3, 1));
    ex.refuse_user_stream = true;
    ex.kill("/private");
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Unavailable; }));
    ex.fill(ex.find("q1"), 4);
    ex.fill(ex.find("q1"), 6);
    ex.fill(ex.find("q2"), 5);
    ex.cancel(ex.find("q2"));
    ex.refuse_user_stream = false;
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    // 报通之前就补完了
    EXPECT_EQ(statuses(1), (List{S::New, S::PartiallyFilled, S::Filled}));
    EXPECT_EQ(statuses(2), (List{S::New, S::PartiallyFilled, S::Canceled}));
    EXPECT_EQ(statuses(3), List{S::New});
    ex.fill(ex.find("q3"), 10);
    ASSERT_TRUE(wait_reports(3, 2));
}

TEST_P(BinanceGatewayOnce, ExpiredListenKeyIsReplaced) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.users[0].listen_key.clear();
    ex.push_user(0, {{"e", "listenKeyExpired"}, {"E", 1}, {"listenKey", "listenKey0x1"}});
    ex.users[0].live_streams.clear();
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Unavailable; }));
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    ex.fill(ex.find("q1"), 10); // 新的流收得到
    ASSERT_TRUE(wait_reports(1, 2));
    // 连接断开期间 key 也过期了：续期被拒，换新的
    ex.users[0].listen_key.clear();
    ex.kill("/private");
    ASSERT_TRUE(run_until([&] { return ex.count("POST", "/fapi/v1/listenKey") == 3; }));
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
}

// 不是我们下的单（强平、手工单）成交了：订单号填 0 交给 core 去对账。
TEST_P(BinanceGatewayOnce, ForeignFillsAndAdoptedOrders) {
    trade();
    test::FakeOrder o{.account = 0,
                      .id = 77,
                      .cl_id = "autoclose-1",
                      .symbol = "BTCUSDT",
                      .side = "SELL",
                      .tif = "IOC",
                      .reduce_only = "",
                      .price = 100'000,
                      .qty = 10};
    ex.orders.push_back(o);
    ex.fill(ex.orders.back(), 10, false);
    ASSERT_TRUE(wait_reports(0, 1));
    EXPECT_EQ(reports(0)[0].fill_qty, 10);
    EXPECT_EQ(reports(0)[0].side, Side::Sell);
    // 上一个进程留下的单
    o.id = 78;
    o.cl_id = "q900";
    ex.orders.push_back(o);
    send(GatewayCmd::Kind::CancelAll, {});
    ASSERT_TRUE(wait_reports(900, 1));
    EXPECT_EQ(statuses(900), List{S::Canceled});
    // 只凭订单号查一张没见过的单：成交按成交列表补，数量以交易所的为准
    o.id = 79;
    o.cl_id = "q901";
    ex.orders.push_back(o);
    ex.mute_user = true;
    ex.fill(ex.orders.back(), 4);
    send(GatewayCmd::Kind::Query, {.cl_id = 901, .instrument_id = 1});
    ASSERT_TRUE(wait_reports(901, 1));
    EXPECT_EQ(statuses(901), List{S::PartiallyFilled});
}

// ---- 快照和全撤 ----

TEST_P(BinanceGatewayOnce, SnapshotCarriesItsId) {
    ex.users[0].positions = {{{"symbol", "BTCUSDT"},
                              {"positionSide", "BOTH"},
                              {"positionAmt", "0.250"},
                              {"entryPrice", "1000.015"},
                              {"markPrice", "1001"},
                              {"liquidationPrice", "800.1"},
                              {"notional", "250"}},
                             {{"symbol", "XRPUSDT"},
                              {"positionSide", "BOTH"},
                              {"positionAmt", "-5"},
                              {"entryPrice", "1"},
                              {"markPrice", "1"},
                              {"liquidationPrice", "0"},
                              {"notional", "-5"}}};
    ex.users[0].positions.push_back(ex.users[0].positions[1]);
    ex.users[0].positions[2]["symbol"] = "SOLUSDT";
    trade();
    send(GatewayCmd::Kind::Snapshot, {.cl_id = 987654321});
    ASSERT_TRUE(run_until([&] { return all<core::PositionState>().size() == 2; }));
    const auto a = all<core::AccountState>().at(0);
    EXPECT_EQ(a.snapshot_id, 987654321);
    EXPECT_EQ(a.account_id, kA);
    EXPECT_EQ(a.n_positions, 2u);
    EXPECT_EQ(a.wallet, 1000 * core::kMoneyOne);
    EXPECT_EQ(a.equity, 1010 * core::kMoneyOne + core::kMoneyOne / 2);
    EXPECT_EQ(a.maint_margin, 320'000'000);
    const auto p = all<core::PositionState>();
    EXPECT_EQ(p[0].snapshot_id, 987654321);
    EXPECT_EQ(p[0].position, 250);
    EXPECT_EQ(p[0].entry_price, 100'002);
    EXPECT_EQ(p[0].liq_price, 80'010);
    EXPECT_EQ(p[1].instrument_id, 0u); // 两个不认识的品种合成一条
    // 主动推送的账户更新不当快照发
    ex.push_user(0, {{"e", "ACCOUNT_UPDATE"}, {"E", 1}, {"T", 1}, {"a", {{"m", "ORDER"}}}});
    settle();
    EXPECT_EQ(all<core::AccountState>().size(), 1u);
}

TEST_P(BinanceGatewayOnce, CancelAllRetriesUntilNothingIsLeft) {
    trade();
    place(1);
    place(2);
    ASSERT_TRUE(wait_reports(1, 1) && wait_reports(2, 1));
    int failures = 0;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/allOpenOrders" && r.get("symbol") == "BTCUSDT" && ++failures <= 2)
            return error(500, -1000);
        return std::nullopt;
    };
    const std::size_t before = all<MdStatus>().size();
    send(GatewayCmd::Kind::CancelAll, {});
    send(GatewayCmd::Kind::Snapshot, {.cl_id = 5});
    place(3); // 全撤期间来的单先压着，免得一起被撤
    ASSERT_TRUE(run_until([&] { return all<MdStatus>().size() > before; }));
    EXPECT_EQ(all<MdStatus>()[before].state, MdStatus::State::Unavailable);
    EXPECT_EQ(all<MdStatus>()[before].instrument_id, 0u);
    EXPECT_TRUE(all<core::AccountState>().empty());
    ASSERT_TRUE(wait_reports(3, 1));
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    ASSERT_TRUE(run_until([&] { return !all<core::AccountState>().empty(); }));
    EXPECT_EQ(statuses(1), (List{S::New, S::Canceled}));
    EXPECT_EQ(statuses(2), (List{S::New, S::Canceled}));
    EXPECT_EQ(statuses(3), List{S::New});
    EXPECT_GE(failures, 3);
}

// ---- 账户 ----

TEST_P(BinanceGatewayTest, AccountsAreIsolated) {
    account(kA);
    account(kB);
    start();
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    place(1, OrderKind::PostOnly, kA);
    place(2, OrderKind::PostOnly, kB);
    ASSERT_TRUE(wait_reports(1, 1, kA) && wait_reports(2, 1, kB));
    EXPECT_EQ(ex.find("q1").account, 0);
    EXPECT_EQ(ex.find("q2").account, 1);
    ex.fill(ex.find("q2"), 10);
    ASSERT_TRUE(wait_reports(2, 2, kB));
    send(GatewayCmd::Kind::CancelAll, {}, kA);
    ASSERT_TRUE(wait_reports(1, 2, kA));
    settle();
    for (const auto& e : all<core::Exec>())
        EXPECT_EQ(e.account_id, e.report.cl_id == 1 ? kA : kB);
    EXPECT_EQ(ex.count("DELETE", "/fapi/v1/allOpenOrders", 1), 0);
    for (const int i : {0, 1}) // 第一张单之前，每个账户每个品种都挂上了死人开关
        for (const char* symbol : {"BTCUSDT", "ETHUSDT"}) {
            const auto armed = std::find_if(ex.log.begin(), ex.log.end(), [&](const Req& r) {
                return r.path == "/fapi/v1/countdownCancelAll" && r.account == i &&
                       r.get("symbol") == symbol;
            });
            const auto first = std::find_if(ex.log.begin(), ex.log.end(), [&](const Req& r) {
                return r.path == "/fapi/v1/order" && r.account == i;
            });
            EXPECT_LT(armed - ex.log.begin(), first - ex.log.begin()) << i << symbol;
        }
}

TEST_P(BinanceGatewayOnce, WrongSettingsRefuseOnlyThatAccount) {
    account(kA);
    account(kB);
    ex.users[1].leverage = 20;
    start();
    ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
    place(1, OrderKind::PostOnly, kA);
    place(2, OrderKind::PostOnly, kB);
    ASSERT_TRUE(wait_reports(1, 1, kA) && wait_reports(2, 1, kB));
    EXPECT_EQ(statuses(1, kA), List{S::New});
    EXPECT_EQ(statuses(2, kB), List{S::Rejected});
    EXPECT_EQ(ex.placed(), 1);
    EXPECT_NE(metrics().find(R"(quant_gateway_account_ready{venue="binance_um",account="22"} 0)"),
              std::string::npos);
    // 改账户设置的接口一次都没碰过
    for (const Req& r : ex.log)
        EXPECT_TRUE(r.method == "GET" || r.path == "/fapi/v1/order" ||
                    r.path == "/fapi/v1/listenKey" || r.path == "/fapi/v1/countdownCancelAll")
            << r.method << r.path;
}

TEST_P(BinanceGatewayOnce, EachBadSettingIsRefused) {
    account(kA);
    using Break = void (*)(test::FakeExchange::User&);
    for (const Break b : std::vector<Break>{[](auto& u) { u.config["dualSidePosition"] = true; },
                                            [](auto& u) { u.config["multiAssetsMargin"] = true; },
                                            [](auto& u) { u.config["canTrade"] = false; },
                                            [](auto& u) { u.fee_burn = true; },
                                            [](auto& u) { u.margin = "ISOLATED"; }}) {
        const auto good = ex.users[0];
        b(ex.users[0]);
        msgs.clear();
        start();
        // 行情照常；只有这一个账户，它被拒之后场所按行情报通
        ASSERT_TRUE(run_until([&] { return state() == MdStatus::State::Ok; }));
        place(1);
        ASSERT_TRUE(wait_reports(1, 1));
        EXPECT_EQ(statuses(1), List{S::Rejected});
        gw->stop();
        ex.users[0] = good;
    }
    EXPECT_EQ(ex.placed(), 0);
}

// 运行中有人打开了 BNB 抵扣：手续费按费率估，之后只许减仓。
TEST_P(BinanceGatewayOnce, FeeInBnbIsEstimatedAndStopsOpening) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.fee_asset = "BNB";
    ex.fill(ex.find("q1"), 10);
    ASSERT_TRUE(wait_reports(1, 2));
    // 1000.00 × 0.010 × 0.02% = 0.002
    EXPECT_EQ(reports(1)[1].fee, 200'000);
    place(2);
    ASSERT_TRUE(wait_reports(2, 1));
    EXPECT_EQ(statuses(2), List{S::Rejected});
    core::OrderRequest close = order(3);
    close.side = Side::Sell;
    close.reduce_only = true;
    send(GatewayCmd::Kind::New, close);
    ASSERT_TRUE(wait_reports(3, 1));
    EXPECT_EQ(statuses(3), List{S::New});
    EXPECT_EQ(ex.find("q3").reduce_only, "true");
}

// 运行中杠杆被人改了：只许减仓；改回来就恢复。
TEST_P(BinanceGatewayOnce, SettingsChangedWhileRunning) {
    trade();
    const auto change = [&](int leverage) {
        ex.users[0].leverage = leverage;
        const int before = ex.count("GET", "/fapi/v1/feeBurn");
        ex.push_user(0, {{"e", "ACCOUNT_CONFIG_UPDATE"},
                         {"E", 1},
                         {"T", 1},
                         {"ac", {{"s", "BTCUSDT"}, {"l", leverage}}}});
        ASSERT_TRUE(run_until([&] { return ex.count("GET", "/fapi/v1/feeBurn") > before; }));
        // 设置的应答和这次快照走同一条连接，快照回来时设置肯定已经处理完了
        const auto n = all<core::AccountState>().size();
        send(GatewayCmd::Kind::Snapshot, {.cl_id = 1});
        ASSERT_TRUE(run_until([&] { return all<core::AccountState>().size() > n; }));
    };
    change(50);
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    EXPECT_EQ(statuses(1), List{S::Rejected});
    change(5);
    place(2);
    ASSERT_TRUE(wait_reports(2, 1));
    EXPECT_EQ(statuses(2), List{S::New});
}

// 推送看不懂，里面可能有一笔成交：把活着的单都查一遍。
TEST_P(BinanceGatewayOnce, UnreadableUserEventTriggersRecovery) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    ex.mute_user = true;
    ex.fill(ex.find("q1"), 10);
    ex.push_user(0, {{"e", "ORDER_TRADE_UPDATE"}, {"E", 1}, {"o", {{"s", "BTCUSDT"}}}});
    ASSERT_TRUE(wait_reports(1, 2));
    EXPECT_EQ(statuses(1), (List{S::New, S::Filled}));
}

// 撤单没有回音：撤单可以重来，不用等 core。
TEST_P(BinanceGatewayTest, CancelWithoutAnswerIsRetried) {
    trade();
    place(1);
    ASSERT_TRUE(wait_reports(1, 1));
    int tries = 0;
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.method == "DELETE" && r.path == "/fapi/v1/order" && ++tries <= 2)
            return error(503, 0);
        return std::nullopt;
    };
    cancel(1);
    ASSERT_TRUE(wait_reports(1, 2));
    EXPECT_EQ(statuses(1), (List{S::New, S::Canceled}));
    EXPECT_EQ(tries, 3);
}

TEST_P(BinanceGatewayOnce, DeadManSwitchFailureIsVisible) {
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/countdownCancelAll" && r.get("symbol") == "ETHUSDT")
            return error(400, -1100);
        return std::nullopt;
    };
    trade();
    ASSERT_TRUE(run_until([&] {
        return metrics().find(R"(quant_gateway_deadman_failures_total{venue="binance_um"} 2)") !=
               std::string::npos;
    }));
    for (const Req& r : ex.log)
        if (r.path == "/fapi/v1/countdownCancelAll") {
            EXPECT_EQ(r.get("countdownTime"), "120000");
        }
}

// ---- 收尾 ----

TEST_P(BinanceGatewayTest, StopIsCleanAndFinal) {
    trade();
    ex.before = [&](const Req& r) -> std::optional<Reply> {
        if (r.path == "/fapi/v1/order")
            return Reply{.hold = true};
        return std::nullopt;
    };
    place(1);
    ASSERT_TRUE(run_until([&] { return ex.placed() == 1; }));
    EXPECT_LT(core::mono_now_ns() - gw->heartbeat_ns(), 2'000'000'000);
    gw->stop();
    gw->stop();
    io.poll();
    const std::size_t n = msgs.size();
    bool ran = false;
    gw->post([&] { ran = true; });
    place(2);
    gw.reset();
    io.poll();
    EXPECT_FALSE(ran);
    EXPECT_EQ(msgs.size(), n);
    EXPECT_TRUE(reports(1).empty()); // 结果不明的单，停机也不编一个结果
}

TEST(BinanceGatewayConfig, BadConfigThrows) {
    const auto rejects = [](auto change) {
        Config c;
        c.market.instruments = {btc()};
        c.accounts = {{.account_id = 1, .credentials = {"k", "s"}, .leverage = 3}};
        change(c);
        try {
            (void)make_gateway(c);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    EXPECT_FALSE(rejects([](Config&) {}));
    EXPECT_TRUE(rejects([](Config& c) { c.market.instruments.clear(); }));
    EXPECT_TRUE(rejects([](Config& c) { c.market.instruments[0].symbol = "BTCUSDC"; }));
    EXPECT_TRUE(rejects([](Config& c) { c.market.bars_from_ns = 1; }));
    EXPECT_TRUE(rejects([](Config& c) { c.accounts.push_back(c.accounts[0]); }));
    EXPECT_TRUE(rejects([](Config& c) { c.accounts[0].leverage = 0; }));
    EXPECT_TRUE(rejects([](Config& c) { c.accounts[0].credentials.secret = ""; }));
    EXPECT_TRUE(rejects([](Config& c) { c.countdown = 1s; }));
    EXPECT_TRUE(rejects([](Config& c) {
        for (std::uint32_t i = 2; i < 40; ++i) {
            auto in = btc();
            in.id = i;
            in.symbol = "X" + std::to_string(i) + "USDT";
            c.market.instruments.push_back(in);
        }
        c.countdown = 10s;
    }));
}

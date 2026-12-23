// 样例来自官方文档，或者 2026-12-23 从主网公开接口录下来的（账户地址、哈希都去掉了）。

#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "quant/core/fixed.hpp"
#include "quant/venues/hyperliquid/parse.hpp"

using namespace quant;
using namespace quant::core;
using namespace quant::venues::hyperliquid;

namespace {

constexpr std::int64_t kRecv = 1'798'040'700'115'000'000;

Instrument btc() {
    Instrument i;
    i.id = 4;
    i.symbol = "BTC";
    i.price_exp = 1;
    i.qty_exp = 5;
    return i;
}
const Universe kUniverse{{"BTC", {.asset = 0, .sz_decimals = 5}},
                         {"HYPE", {.asset = 159, .sz_decimals = 2}}};

TEST(HyperliquidParse, PriceTickFollowsOfficialExamples) {
    // 官方 Tick and lot size 页：1234.5 可以、1234.56 不行；0.001234 可以、0.0012345 不行（位数）；
    // szDecimals = 1 时 0.01234 可以、0.012345 不行；整数价格总是可以，例如 123456
    auto ok = [](std::string_view text, int price_exp) {
        const auto raw = parse_fixed(text, price_exp);
        return raw && *raw % price_tick(*raw, price_exp) == 0;
    };
    EXPECT_TRUE(ok("1234.5", 6));
    EXPECT_FALSE(ok("1234.56", 6));
    EXPECT_TRUE(ok("0.001234", 6));
    EXPECT_FALSE(ok("0.0012345", 6));
    EXPECT_TRUE(ok("0.01234", 5));
    EXPECT_FALSE(ok("0.012345", 5));
    EXPECT_TRUE(ok("123456", 1));
    EXPECT_TRUE(ok("1234567", 0));
    EXPECT_FALSE(ok("123456.7", 1));
    EXPECT_TRUE(ok("99999", 1));
    EXPECT_FALSE(ok("12345.6", 1));
}

TEST(HyperliquidParse, MarketFrames) {
    MarketParser p({btc()});
    auto f = p.parse(
        kRecv, R"({"channel":"bbo","data":{"coin":"BTC","time":1798040699955,"bbo":[)"
               R"({"px":"46387.0","sz":"1.63419","n":12},{"px":"46388.0","sz":"4.1","n":9}]}})");
    ASSERT_EQ(f.kind, MarketFrame::Kind::Bbo);
    const auto b = std::get<Bbo>(f.msg);
    EXPECT_EQ(b.exch_ts, 1'798'040'699'955'000'000);
    EXPECT_EQ(b.recv_ts, kRecv);
    EXPECT_EQ(b.bid, 463'870);
    EXPECT_EQ(b.bid_qty, 163'419);
    EXPECT_EQ(b.ask, 463'880);
    EXPECT_EQ(b.ask_qty, 410'000);
    EXPECT_EQ(f.exch_ms, 1'798'040'699'955);

    f = p.parse(kRecv,
                R"({"channel":"candle","data":{"t":1798040640000,"T":1798040699999,"s":"BTC",)"
                R"("i":"1m","o":"46331.0","c":"46389.0","h":"46440.0","l":"46330.0",)"
                R"("v":"38.21381","n":582}})");
    ASSERT_EQ(f.kind, MarketFrame::Kind::Candle);
    const auto k = std::get<Kline>(f.msg);
    EXPECT_EQ(k.open_time_ns, 1'798'040'640'000'000'000);
    EXPECT_EQ(k.high, 464'400);
    EXPECT_EQ(k.volume, 3'821'381);

    f = p.parse(kRecv,
                R"({"channel":"activeAssetCtx","data":{"coin":"BTC","ctx":{"funding":)"
                R"("-0.0000149951","openInterest":"1.0","oraclePx":"46400.0","markPx":"46386.0",)"
                R"("midPx":null}}})");
    ASSERT_EQ(f.kind, MarketFrame::Kind::Funding);
    const auto x = std::get<Funding>(f.msg);
    EXPECT_EQ(x.rate, -1'500); // −1499.51 四舍五入
    EXPECT_EQ(x.settled, 0u);
    EXPECT_EQ(x.next_ns % 3'600'000'000'000, 0);
    EXPECT_GT(x.next_ns, kRecv);

    EXPECT_EQ(p.parse(kRecv, R"({"channel":"bbo","data":{"coin":"BTC","time":1798040699955,)"
                             R"("bbo":[null,{"px":"1.0","sz":"1.0","n":1}]}})")
                  .kind,
              MarketFrame::Kind::Empty);
    EXPECT_EQ(p.parse(kRecv, R"({"channel":"pong"})").kind, MarketFrame::Kind::Pong);
    f = p.parse(kRecv, R"({"channel":"subscriptionResponse","data":{"method":"subscribe",)"
                       R"("subscription":{"type":"candle","interval":"1m","coin":"BTC"}}})");
    EXPECT_EQ(f.kind, MarketFrame::Kind::Ack);
    EXPECT_EQ(f.channel, "candle/BTC");
    EXPECT_EQ(p.parse(kRecv, R"({"channel":"error","data":"Invalid subscription"})").error,
              "Invalid subscription");
}

TEST(HyperliquidParse, BadMarketFramesThrow) {
    MarketParser p({btc()});
    auto bbo = [](const std::string& bid, const std::string& ask) {
        return R"({"channel":"bbo","data":{"coin":"BTC","time":1798040699955,"bbo":[{"px":")" +
               bid + R"(","sz":"1.0","n":1},{"px":")" + ask + R"(","sz":"1.0","n":1}]}})";
    };
    auto candle = [](const std::string& t, const std::string& o, const std::string& h) {
        return R"({"channel":"candle","data":{"t":)" + t +
               R"(,"T":1798040699999,"s":"BTC","i":"1m","o":")" + o + R"(","c":"2.0","h":")" + h +
               R"(","l":"1.0","v":"1.0","n":1}})";
    };
    EXPECT_NO_THROW(p.parse(kRecv, bbo("1.0", "2.0")));
    EXPECT_NO_THROW(p.parse(kRecv, candle("1798040640000", "2.0", "3.0")));
    const std::vector<std::string> bad{
        "",
        "{",
        "[]",
        "null",
        "{}",
        R"({"channel":"trades","data":[]})",
        bbo("0", "2.0"),
        bbo("-1.0", "2.0"),
        bbo("2.0", "2.0"),
        bbo("3.0", "2.0"),
        bbo("1.05", "2.0"), // 小数位比 6 − szDecimals 还多
        bbo("1e3", "2000"),
        bbo("nan", "2.0"),
        bbo("99999999999999999999", "2.0"),
        candle("1798040640001", "2.0", "3.0"),
        candle("-60000", "2.0", "3.0"),
        candle("9223372036854775807", "2.0", "3.0"),
        candle("1798040640000", "0.0", "3.0"),
        candle("1798040640000", "2.0", "1.5"), // 最高价比开盘价低
        R"({"channel":"bbo","data":{"coin":"ETH","time":1,"bbo":[]}})",
        R"({"channel":"activeAssetCtx","data":{"coin":"BTC","ctx":{"funding":"0.0001","oraclePx":"0.0","markPx":"1.0"}}})",
        R"({"channel":"activeAssetCtx","data":{"coin":"BTC","ctx":{"funding":"0.000012345x","oraclePx":"1.0","markPx":"1.0"}}})",
    };
    for (const auto& text : bad)
        EXPECT_THROW(p.parse(kRecv, text), ParseError) << text;
}

TEST(HyperliquidParse, OrderUpdates) {
    AccountParser p;
    auto one = [&](const std::string& status, const std::string& left) {
        const auto f = p.frame(
            R"({"channel":"orderUpdates","data":[{"order":{"coin":"HYPE","side":"A","limitPx":"65.727",)"
            R"("sz":")" +
                left +
                R"(","oid":641718722300,"timestamp":1798040408100,"origSz":"14.46",)"
                R"("cloid":"0x7175616e74000001000000000000002a"},"status":")" +
                status +
                R"(","statusTimestamp":1798040408219},)"
                // 不是我们的单一律跳过，字段再怪也不影响同一帧里别的：仓位止盈止损的数量是 0，
                // 状态是 triggered；还有别人的编号、别的交易区
                R"({"order":{"coin":"BTC","side":"A","limitPx":"46000.0","sz":"0.0","oid":1,)"
                R"("timestamp":1798040408100,"origSz":"0.0","cloid":null},"status":"triggered",)"
                R"("statusTimestamp":1798040408219},)"
                R"({"order":{"coin":"BTC","cloid":"0x00000000000000000000000000000001"}},)"
                R"({"order":{"coin":"xyz:ZHIPU"},"status":"open"}]})",
            kUniverse);
        EXPECT_EQ(f.orders.size(), 1u);
        return f.orders.at(0);
    };
    const auto open = one("open", "14.46");
    EXPECT_EQ(open.state, OrderUpdate::State::Open);
    EXPECT_EQ(open.order.cl_id, 42u);
    EXPECT_EQ(open.order.price, 657'270);
    EXPECT_EQ(open.order.qty, 1'446);
    EXPECT_EQ(open.order.side, Side::Sell);
    EXPECT_EQ(open.status_ms, 1'798'040'408'219);
    EXPECT_FALSE(open.order.reduce_only); // 推送里没有这个字段
    const std::vector<std::tuple<std::string, OrderUpdate::State, RejectReason>> cases{
        {"filled", OrderUpdate::State::Filled, RejectReason::None},
        {"canceled", OrderUpdate::State::Canceled, RejectReason::None},
        {"scheduledCancel", OrderUpdate::State::Canceled, RejectReason::None},
        {"marginCanceled", OrderUpdate::State::Canceled, RejectReason::InsufficientFunds},
        {"selfTradeCanceled", OrderUpdate::State::Canceled, RejectReason::None},
        {"liquidatedCanceled", OrderUpdate::State::Canceled, RejectReason::None},
        {"iocCancelRejected", OrderUpdate::State::Canceled, RejectReason::None},
        {"badAloPxRejected", OrderUpdate::State::Rejected, RejectReason::WouldCross},
        {"tickRejected", OrderUpdate::State::Rejected, RejectReason::BadPrice},
        {"minTradeNtlRejected", OrderUpdate::State::Rejected, RejectReason::BelowMinNotional},
        {"perpMarginRejected", OrderUpdate::State::Rejected, RejectReason::InsufficientFunds},
        {"oracleRejected", OrderUpdate::State::Rejected, RejectReason::None},
    };
    for (const auto& [status, state, reason] : cases) {
        const auto u = one(status, "4.46");
        EXPECT_EQ(u.state, state) << status;
        EXPECT_EQ(u.reason, reason) << status;
        EXPECT_EQ(u.order.qty - u.order.remaining, 1'000);
    }
    EXPECT_THROW(one("somethingNew", "1.0"), ParseError);
    EXPECT_THROW(one("open", "15.0"), ParseError); // 剩的比下的还多
}

TEST(HyperliquidParse, FillsAndAccount) {
    AccountParser p;
    const std::string fill =
        R"({"coin":"HYPE","px":"65.727","sz":"14.46","side":"B","time":1798040408219,)"
        R"("startPosition":"134.29","dir":"Open Long","closedPnl":"0.0","oid":641718722300,)"
        R"("crossed":false,"fee":"-0.009504","tid":647994946922358,)"
        R"("cloid":"0x00000000000000000000000000000001","feeToken":"USDC","twapId":null})";
    const auto f = p.frame(
        R"({"channel":"userFills","data":{"isSnapshot":true,"user":"0x0","fills":[)" + fill + "]}}",
        kUniverse);
    EXPECT_TRUE(f.snapshot);
    ASSERT_EQ(f.fills.size(), 1u);
    EXPECT_EQ(f.fills[0].fee, -950'400);
    EXPECT_TRUE(f.fills[0].maker);
    EXPECT_TRUE(f.fills[0].foreign);
    EXPECT_FALSE(f.fills[0].cl_id);
    EXPECT_EQ(f.fills[0].tid, 647'994'946'922'358u);

    // 官方文档 clearinghouseState 的样例，去掉用不到的字段
    const auto account = [&](const std::string& type, const std::string& margin,
                             const std::string& coin = "HYPE") {
        return p.account(
            R"({"assetPositions":[{"position":{"coin":")" + coin +
                R"(","entryPx":"65.98605","leverage":{"type":")" + margin +
                R"(","value":20},"liquidationPx":null,"szi":"-0.33","unrealizedPnl":"-0.0134"},)"
                R"("type":")" +
                type +
                R"("}],"crossMaintenanceMarginUsed":"0.0","marginSummary":)"
                R"({"accountValue":"13109.482328"},"time":1708622398623})",
            kUniverse);
    };
    const auto a = account("oneWay", "cross");
    EXPECT_EQ(a.equity, 1'310'948'232'800);
    EXPECT_EQ(a.wallet, 1'310'949'572'800);
    ASSERT_EQ(a.positions.size(), 1u);
    EXPECT_EQ(a.positions[0].qty, -33);
    EXPECT_EQ(a.positions[0].entry_price, 659'861);
    EXPECT_EQ(a.positions[0].liq_price, 0);
    EXPECT_EQ(a.problem(), "");
    // 网关不支持的持仓：不抛异常，权益和持仓照给，另外写明原因
    for (const auto& odd : {account("hedge", "cross"), account("oneWay", "isolated")}) {
        EXPECT_NE(odd.problem(), "");
        EXPECT_EQ(odd.equity, a.equity);
        EXPECT_EQ(odd.positions.at(0).qty, -33);
    }
    const auto unlisted = account("oneWay", "cross", "NEW");
    EXPECT_EQ(unlisted.wallet, a.wallet);
    EXPECT_EQ(unlisted.positions.at(0).qty, 0); // 不知道小数位
    EXPECT_EQ(unlisted.problem(), "NEW 的持仓不在品种表里");
}

TEST(HyperliquidParse, ExchangeReplies) {
    AccountParser p;
    // 官方文档 Exchange endpoint 的样例
    auto r = p.exchange(
        R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
        R"({"resting":{"oid":77738308}},{"error":"Order must have minimum value of $10."},)"
        R"({"filled":{"totalSz":"0.02","avgPx":"1891.4","oid":77747314}}]}}})");
    ASSERT_EQ(r.statuses.size(), 3u);
    EXPECT_EQ(r.statuses[0].oid, 77'738'308u);
    EXPECT_EQ(reject_reason(r.statuses[1].error), RejectReason::BelowMinNotional);
    EXPECT_EQ(r.statuses[2].total_sz, "0.02");
    r = p.exchange(
        R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})");
    EXPECT_EQ(r.statuses[0].kind, ExchangeReply::Status::Kind::Success);
    EXPECT_TRUE(p.exchange(R"({"status":"ok","response":{"type":"default"}})").ok);
    r = p.exchange(R"({"status":"err","response":"nonce too low"})");
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.error, "nonce too low");
    EXPECT_THROW(p.exchange("<html>"), ParseError);
    EXPECT_THROW(p.exchange(R"({"status":"ok"})"), ParseError);
}

TEST(HyperliquidParse, SmallQueries) {
    AccountParser p;
    const auto u = p.universe(
        R"({"universe":[{"name":"BTC","szDecimals":5},)"
        R"({"name":"MATIC","szDecimals":1,"isDelisted":true},{"name":"HYPE","szDecimals":2}]})");
    EXPECT_EQ(u.at("HYPE").asset, 2u); // 下架的也占一个编号
    EXPECT_TRUE(u.at("MATIC").delisted);
    EXPECT_THROW(p.universe(R"({"universe":[]})"), ParseError);
    EXPECT_FALSE(p.order_status(R"({"status":"unknownOid"})", kUniverse));
    // 官方文档 orderStatus 的样例，换成我们的编号
    const auto o = p.order_status(
        R"({"status":"order","order":{"order":{"coin":"HYPE","side":"A","limitPx":"2412.7",)"
        R"("sz":"0.0","oid":1,"timestamp":1724361546645,"triggerCondition":"N/A",)"
        R"("isTrigger":false,"triggerPx":"0.0","children":[],"isPositionTpsl":false,)"
        R"("reduceOnly":true,"orderType":"Market","origSz":"0.76","tif":"FrontendMarket",)"
        R"("cloid":"0x7175616e74000001000000000000002a"},"status":"filled",)"
        R"("statusTimestamp":1724361546645}})",
        kUniverse);
    ASSERT_TRUE(o);
    EXPECT_TRUE(o->order.reduce_only);
    EXPECT_EQ(o->order.qty, 76);
    std::string unknown;
    using Orders = std::vector<std::pair<std::uint32_t, std::uint64_t>>;
    EXPECT_EQ(p.open_orders(R"([{"coin":"HYPE","oid":7},{"coin":"@107","oid":8},)"
                            R"({"coin":"PURR/USDC","oid":9},{"coin":"xyz:NVDA","oid":10}])",
                            kUniverse, unknown),
              (Orders{{159, 7}}));
    EXPECT_EQ(unknown, "");
    EXPECT_TRUE(p.open_orders(R"([{"coin":"kNEW2","oid":7}])", kUniverse, unknown).empty());
    EXPECT_EQ(unknown, "kNEW2");
    EXPECT_EQ(p.actions_left(R"({"nRequestsUsed":2890,"nRequestsCap":10001,"nRequestsSurplus":5})"),
              7'116);
    EXPECT_EQ(p.role(R"({"role":"agent","data":{"user":"0x01"}})").owner, "0x01");
    EXPECT_EQ(p.top_of_book(R"({"levels":[[{"px":"1.0"}],[{"px":"1.1"}]]})", 1),
              (std::pair<std::int64_t, std::int64_t>{10, 11}));
    EXPECT_EQ(p.top_of_book(R"({"levels":[[],[{"px":"1.1"}]]})", 1),
              (std::pair<std::int64_t, std::int64_t>{0, 11}));
    EXPECT_EQ(p.top_of_book(R"({"levels":[[{"px":"1.1"}],[]]})", 1),
              (std::pair<std::int64_t, std::int64_t>{11, 0}));
    for (const char* bad : {R"({"levels":[[{"px":"1.0"}]]})", R"({"levels":[[{"px":"0"}],[]]})",
                            R"({"levels":[[{"px":"1.1"}],[{"px":"1.1"}]]})"})
        EXPECT_THROW(p.top_of_book(bad, 1), ParseError) << bad;
    const auto f = p.funding(R"([{"coin":"BTC","fundingRate":"0.0000125","time":1798038000052}])");
    EXPECT_EQ(f.at(0), (std::pair<std::int64_t, std::int64_t>{1'798'038'000'052, 1'250}));
}

} // namespace

#include "quant/venues/binance/parser.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "fake_exchange.hpp"

using namespace quant;
using namespace quant::venues::binance;
using test::btc;
using test::eth;

namespace {

const std::vector<core::Instrument> kBoth{btc(), eth()};

// 2026-12-23 从 fstream.binance.com 录的原始帧。
constexpr std::string_view kKline =
    R"({"stream":"btcusdt@kline_1m","data":{"e":"kline","E":1798040160177,"s":"BTCUSDT","k":{"t":1798040100000,"T":1798040159999,"s":"BTCUSDT","i":"1m","f":8575063281,"L":8575067537,"o":"46287.50","c":"46316.20","h":"46350.00","l":"46287.40","v":"178.959","n":4257,"x":true,"q":"8290765.71910","V":"58.738","Q":"2720682.71310","B":"0"}}})";
constexpr std::string_view kBook =
    R"({"stream":"btcusdt@bookTicker","data":{"e":"bookTicker","u":12528299497788,"s":"BTCUSDT","ps":"BTCUSDT","b":"46334.90","B":"12.574","a":"46335.00","A":"0.268","T":1798040123649,"E":1798040123649,"st":1}})";
constexpr std::string_view kMark =
    R"({"stream":"btcusdt@markPrice@1s","data":{"e":"markPriceUpdate","E":1798040125000,"s":"BTCUSDT","p":"46337.50000000","ap":"46337.50000000","P":"46417.69986807","i":"46354.81282609","r":"0.00010000","T":1798041600000,"st":1}})";

std::string replaced(std::string_view text, std::string_view from, std::string_view to) {
    std::string s(text);
    const auto at = s.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    return s.replace(at, from.size(), to);
}

bool rejects(std::string_view frame) {
    FrameParser p(kBoth);
    core::Msg out;
    try {
        (void)p.parse(frame, 1, out);
        return false;
    } catch (const ParseError&) {
        return true;
    }
}

} // namespace

TEST(BinanceParser, RealMarketFrames) {
    FrameParser p(kBoth);
    core::Msg m;
    ASSERT_TRUE(p.parse(kKline, 77, m));
    const auto k = std::get<core::Kline>(m);
    EXPECT_EQ(k.instrument_id, 1u);
    EXPECT_EQ(k.exch_ts, 1798040160177'000'000);
    EXPECT_EQ(k.recv_ts, 77);
    EXPECT_EQ(k.open_time_ns, 1798040100'000'000'000);
    EXPECT_EQ(k.open, 4628750);
    EXPECT_EQ(k.high, 4635000);
    EXPECT_EQ(k.low, 4628740);
    EXPECT_EQ(k.close, 4631620);
    EXPECT_EQ(k.volume, 178959);
    EXPECT_EQ(k.backfill, 0u);

    ASSERT_TRUE(p.parse(kBook, 78, m));
    const auto b = std::get<core::Bbo>(m);
    EXPECT_EQ(b.bid, 4633490);
    EXPECT_EQ(b.bid_qty, 12574);
    EXPECT_EQ(b.ask, 4633500);
    EXPECT_EQ(b.ask_qty, 268);
    EXPECT_EQ(b.exch_ts, 1798040123649'000'000);

    ASSERT_TRUE(p.parse(kMark, 79, m));
    const auto f = std::get<core::Funding>(m);
    EXPECT_EQ(f.mark, 4633750);
    EXPECT_EQ(f.index, 4635481); // 46354.81282609 四舍五入到两位
    EXPECT_EQ(f.rate, 10'000);
    EXPECT_EQ(f.next_ns, 1798041600'000'000'000);
    EXPECT_EQ(f.settled, 0u);
}

TEST(BinanceParser, SkipsUnclosedBarsAndSubscriptionReplies) {
    FrameParser p(kBoth);
    core::Msg m;
    EXPECT_FALSE(p.parse(replaced(kKline, R"("x":true)", R"("x":false)"), 1, m));
    EXPECT_FALSE(p.parse(R"({"result":null,"id":1})", 1, m));
    // 不带外面那层的单条流
    EXPECT_TRUE(
        p.parse(R"({"e":"bookTicker","s":"ETHUSDT","b":"1","B":"1","a":"2","A":"1","E":5})", 1, m));
    EXPECT_EQ(std::get<core::Bbo>(m).instrument_id, 2u);
}

TEST(BinanceParser, RejectsBadFrames) {
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
             {R"("b":"46334.90")", R"("b":"0")"},
             {R"("b":"46334.90")", R"("b":"-1.00")"},
             {R"("b":"46334.90")", R"("b":46334.90)"},
             {R"("b":"46334.90")", R"("b":"46334.901")"}, // 比品种的精度细，不能悄悄截断
             {R"("b":"46334.90")", R"("b":"46335.00")"},  // 买卖价交叉
             {R"("b":"46334.90")", R"("b":"")"},
             {R"("b":"46334.90",)", ""},
             {R"("B":"12.574")", R"("B":"-12.574")"},
             {R"("E":1798040123649)", R"("E":0)"},
             {R"("E":1798040123649)", R"("E":99999999999999999)"},
             {R"("s":"BTCUSDT")", R"("s":"DOGEUSDT")"},
             {R"("e":"bookTicker")", R"("e":"aggTrade")"}})
        EXPECT_TRUE(rejects(replaced(kBook, from, to))) << from << " → " << to;
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
             {R"("h":"46350.00")", R"("h":"46300.00")"}, // 最高价低于收盘价
             {R"("l":"46287.40")", R"("l":"46290.00")"},
             {R"("l":"46287.40")", R"("l":"0.00")"},
             {R"("t":1798040100000)", R"("t":1798040100001)"},
             {R"("i":"1m")", R"("i":"5m")"},
             {R"("x":true)", R"("x":1)"}})
        EXPECT_TRUE(rejects(replaced(kKline, from, to))) << from << " → " << to;
    EXPECT_TRUE(rejects(replaced(kMark, R"("p":"46337.50000000")", R"("p":"0.00000000")")));
    EXPECT_TRUE(rejects(replaced(kMark, R"("p":"46337.50000000")", R"("p":"1.23x")")));
    for (const char* text : {"", "{", "[]", "null", "{}", "1", R"({"data":{}})", "{\"e\":", "\xff"})
        EXPECT_TRUE(rejects(text)) << text;
    // 截断只许报错。最后两个括号除外：数据都读到了才用得着它们，simdjson 不去看
    for (std::size_t n = 0; n + 2 < kKline.size(); ++n)
        EXPECT_TRUE(rejects(kKline.substr(0, n))) << n;
}

// 夹具：2026-12-23 从 fapi.binance.com 取的一次应答。
TEST(BinanceParser, RealKlinesResponse) {
    const auto rows = parse_klines(
        R"([[1798039980000,"46323.00","46370.00","46315.20","46363.70","169.231",1798040039999,"7842203.16680",3978,"72.258","3348433.30770","0"],[1798040040000,"46363.80","46374.00","46269.10","46287.50","225.609",1798040099999,"10447706.44260",6865,"63.223","2928046.16160","0"]])",
        btc(), 9);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[1].open_time_ns, 1798040040'000'000'000);
    EXPECT_EQ(rows[1].open, 4636380);
    EXPECT_EQ(rows[1].high, 4637400);
    EXPECT_EQ(rows[1].low, 4626910);
    EXPECT_EQ(rows[1].close, 4628750);
    EXPECT_EQ(rows[1].volume, 225609);
    EXPECT_EQ(rows[1].backfill, 1u);
    EXPECT_THROW(parse_klines(R"([[1,2,3]])", btc(), 9), ParseError);
    EXPECT_THROW(parse_klines(R"({"code":-1})", btc(), 9), ParseError);
    EXPECT_THROW(parse_klines(R"([["1798039980000","1","1","1","1","1"]])", btc(), 9), ParseError);
}

TEST(BinanceParser, RealFundingRates) {
    const auto rows = parse_funding_rates(
        R"([{"symbol":"BTCUSDT","fundingTime":1797984000003,"fundingRate":"0.00010000","markPrice":"48020.20000000","rateType":"Regular"},{"symbol":"BTCUSDT","fundingTime":1798012800000,"fundingRate":"-0.00012500","markPrice":"47425.13676812","rateType":"Regular"},{"symbol":"BTCUSDT","fundingTime":1798012800004,"fundingRate":"0.00100000","markPrice":"47425.13676812","rateType":"Special"}])",
        btc(), 9);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].next_ns, 1797984000'000'000'000); // 晚 3 毫秒也算整点那次
    EXPECT_EQ(rows[0].settled, 1u);
    EXPECT_EQ(rows[0].rate, 10'000);
    EXPECT_EQ(rows[1].mark, 4742514);
    EXPECT_EQ(rows[1].rate, -12'500 + 100'000); // 同一次结算的两种费率合在一起
}

// 应答样例照官方文档，换成我们的订单号。
TEST(BinanceParser, OrderResponse) {
    const Symbols symbols = index_symbols(kBoth);
    const std::string body =
        R"({"clientOrderId":"q42","cumQty":"0","cumQuote":"0","executedQty":"0.004","orderId":22542179,"avgPrice":"0.00000","origQty":"0.010","price":"9000.10","reduceOnly":false,"side":"BUY","positionSide":"BOTH","status":"PARTIALLY_FILLED","symbol":"BTCUSDT","timeInForce":"GTX","type":"LIMIT","updateTime":1566818724722})";
    const OrderInfo o = parse_order(body, symbols);
    EXPECT_EQ(o.cl_id, 42u);
    EXPECT_EQ(o.instrument_id, 1u);
    EXPECT_EQ(o.order_id, 22542179);
    EXPECT_EQ(o.price, 900010);
    EXPECT_EQ(o.qty, 10);
    EXPECT_EQ(o.executed, 4);
    EXPECT_EQ(o.state, OrderInfo::State::Open);
    EXPECT_EQ(parse_order(replaced(body, "PARTIALLY_FILLED", "EXPIRED"), symbols).state,
              OrderInfo::State::Canceled);
    EXPECT_THROW(parse_order(replaced(body, "PARTIALLY_FILLED", "WHAT"), symbols), ParseError);
    EXPECT_THROW(parse_order(replaced(body, R"("0.004")", R"("0.011")"), symbols), ParseError);
    EXPECT_THROW(parse_order(replaced(body, "22542179", "1.5"), symbols), ParseError);
}

TEST(BinanceParser, AccountAndPositions) {
    const Symbols symbols = index_symbols(kBoth);
    const std::string rows =
        R"([{"symbol":"BTCUSDT","positionSide":"BOTH","positionAmt":"-0.500","entryPrice":"6563.66500","breakEvenPrice":"0.0","markPrice":"6679.50671178","unRealizedProfit":"1","liquidationPrice":"5930.78000000","isolatedMargin":"0","notional":"-3339.75335589","marginAsset":"USDT"},{"symbol":"ETHUSDT","positionSide":"BOTH","positionAmt":"0.000","entryPrice":"0.0","markPrice":"1","liquidationPrice":"0","notional":"0"},{"symbol":"COOKIEUSDT","positionSide":"BOTH","positionAmt":"63.5","entryPrice":"0.1","markPrice":"0.2","liquidationPrice":"0","notional":"12.7"}])";
    const auto list = parse_positions(rows, symbols);
    ASSERT_EQ(list.size(), 2u);
    EXPECT_EQ(list[0].position, -500);
    EXPECT_EQ(list[0].entry_price, 656367); // 6563.665 进位
    EXPECT_EQ(list[0].mark, 667951);
    EXPECT_EQ(list[0].liq_price, 593078);
    EXPECT_EQ(list[0].notional, -333975335589);
    EXPECT_EQ(list[1].instrument_id, 0u);
    EXPECT_EQ(list[1].symbol, "COOKIEUSDT");
    EXPECT_THROW(parse_positions(replaced(rows, R"("BOTH")", R"("LONG")"), symbols), ParseError);

    const auto a = parse_account(
        R"({"totalInitialMargin":"0.0","totalMaintMargin":"1.5","totalWalletBalance":"103.12345678","totalUnrealizedProfit":"-3","totalMarginBalance":"100.12345678"})");
    EXPECT_EQ(a.wallet, 10'312'345'678);
    EXPECT_EQ(a.equity, 10'012'345'678);
    EXPECT_EQ(a.maint_margin, 150'000'000);
    EXPECT_THROW(parse_account("{}"), ParseError);
}

// 事件样例照官方文档。
TEST(BinanceParser, UserEvents) {
    const Symbols symbols = index_symbols(kBoth);
    const std::string fill =
        R"({"e":"ORDER_TRADE_UPDATE","E":1568879465651,"T":1568879465650,"o":{"s":"BTCUSDT","c":"q7","S":"SELL","o":"LIMIT","f":"GTC","q":"0.003","p":"9910.00","ap":"9910.50","sp":"0","x":"TRADE","X":"PARTIALLY_FILLED","i":8886774,"l":"0.001","z":"0.002","L":"9910.50","N":"USDT","n":"0.00396420","T":1568879465650,"t":88,"b":"0","a":"9.91","m":true,"R":false,"wt":"CONTRACT_PRICE","ot":"LIMIT","ps":"BOTH","cp":false,"rp":"0","pP":false,"V":"NONE","pm":"NONE","gtd":0}})";
    UserEvent ev = parse_user_event(fill, symbols);
    ASSERT_EQ(ev.kind, UserEvent::Kind::Order);
    EXPECT_EQ(ev.order.cl_id, 7u);
    EXPECT_EQ(ev.order.executed, 2);
    ASSERT_TRUE(ev.trade);
    EXPECT_EQ(ev.trade->id, 88);
    EXPECT_EQ(ev.trade->qty, 1);
    EXPECT_EQ(ev.trade->price, 991050);
    EXPECT_EQ(ev.trade->fee, 396'420);
    EXPECT_TRUE(ev.trade->is_maker);
    EXPECT_EQ(ev.trade->side, core::Side::Sell);

    ev = parse_user_event(replaced(fill, R"("N":"USDT")", R"("N":"BNB")"), symbols);
    EXPECT_FALSE(ev.trade->fee_in_usdt);
    EXPECT_EQ(ev.trade->fee, 0);
    ev = parse_user_event(replaced(fill, R"("t":88)", R"("t":0)"), symbols);
    EXPECT_FALSE(ev.trade);

    EXPECT_EQ(parse_user_event(R"({"e":"listenKeyExpired","E":1,"listenKey":"abc"})", symbols).kind,
              UserEvent::Kind::ListenKeyExpired);
    EXPECT_EQ(
        parse_user_event(R"({"e":"ACCOUNT_CONFIG_UPDATE","E":1,"T":1,"ac":{"s":"BTCUSDT","l":25}})",
                         symbols)
            .kind,
        UserEvent::Kind::SettingsChanged);
    EXPECT_EQ(
        parse_user_event(
            R"({"e":"ACCOUNT_UPDATE","E":1,"T":1,"a":{"m":"MARGIN_TYPE_CHANGE","B":[],"P":[]}})",
            symbols)
            .kind,
        UserEvent::Kind::SettingsChanged);
    EXPECT_EQ(
        parse_user_event(R"({"e":"ACCOUNT_UPDATE","E":1,"T":1,"a":{"m":"ORDER"}})", symbols).kind,
        UserEvent::Kind::Other);
    EXPECT_THROW(parse_user_event("{}", symbols), ParseError);
    // 报错里不能带原文，里面可能有 listenKey
    try {
        (void)parse_user_event(R"({"listenKey":"topsecret",)", symbols);
        FAIL();
    } catch (const ParseError& e) {
        EXPECT_EQ(std::string(e.what()).find("topsecret"), std::string::npos);
    }
}

TEST(BinanceParser, ClientOrderIdRoundTrip) {
    for (const std::uint64_t id : {1ull, 42ull, 18446744073709551615ull}) {
        const std::string s = client_order_id(id);
        EXPECT_LE(s.size(), 36u);
        EXPECT_EQ(parse_client_order_id(s), id);
    }
    for (const char* s : {"", "q", "q0", "q007", "q-1", "q1x", "x1", "autoclose-123",
                          "adl_autoclose", "q18446744073709551616"})
        EXPECT_EQ(parse_client_order_id(s), 0u) << s;
}

// 官方文档的例子，钥匙是文档里公开的样例。前两条来自 USDⓈ-M Futures → General Info →
// SIGNED Endpoint Examples；例 3 的命令行里 timestamp= 后面多一个空格，签名是连空格一起算的。
// 第三条来自 WebSocket API → Request security（现货文档，合约的算法一样：参数按名字排好再签）。
TEST(BinanceSign, OfficialExamples) {
    const char* secret = "2b5eb11e18796d12d88f13dc27dbbd02c2cc51ff7059765ed9821957d82bb4d9";
    EXPECT_EQ(sign(secret, "symbol=BTCUSDT&side=BUY&type=LIMIT&quantity=1&price=9000&timeInForce="
                           "GTC&recvWindow=5000&timestamp=1591702613943"),
              "3c661234138461fcc7a7d8746c6558c9842d4e10870d2ecbedf7777cad694af9");
    EXPECT_EQ(sign(secret, "symbol=BTCUSDT&side=BUY&type=LIMIT&timeInForce=GTCquantity=1&price="
                           "9000&recvWindow=5000&timestamp= 1591702613943"),
              "f9d0ae5e813ef6ccf15c2b5a434047a0181cb5a342b903b367ca6d27a66e36f2");
    EXPECT_EQ(sign("NhqPtmdSJYdKjVHjA7PZj4Mge3R5YNiP1e3UZjInClVN65XAbvqqM6A7H5fATj0j",
                   "apiKey=vmPUZE6mv9SD5VNHk4HlWFsOr6aKE2zvsw0MuIgwCIPy6utIco14y7Ju91duEh8A&"
                   "newOrderRespType=ACK&price=52000.00&quantity=0.01000000&recvWindow=100&"
                   "side=SELL&symbol=BTCUSDT&timeInForce=GTC&timestamp=1645423376532&type=LIMIT"),
              "cc15477742bd704c29492d96c7ead9414dfd8e0ec4a00f947bb5bb454ddbd08a");
}

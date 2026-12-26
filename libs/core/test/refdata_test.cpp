// 股票合约的分红和拆股：refdata.json 旁边的 corp_actions.json。其余字段的测试在 libs/sim。
#include "quant/core/refdata.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

using namespace quant::core;
namespace fs = std::filesystem;

namespace {

std::string instrument(int id, const std::string& venue, const std::string& symbol,
                       const std::string& more = "") {
    return R"({"id":)" + std::to_string(id) + R"(,"venue":")" + venue +
           R"(","kind":"perp","symbol":")" + symbol +
           R"(","price_exp":2,"qty_exp":2,"tick":"0.01","lot":"0.01","min_notional":"5",
           "maker_fee":"0.0002","taker_fee":"0.0005","slippage":"0.001")" +
           more + "}";
}
const std::string kStock = R"(,"market":"EQUITY")";

std::string split(const std::string& venue, const std::string& symbol, const std::string& more) {
    return R"({"venue":")" + venue + R"(","symbol":")" + symbol +
           R"(","kind":"split","ex_date":"2026-11-20","treatment":"x",)" + more + "}";
}
// 分红：先有预估，再有确定的。第一条是后来才从别处补进表里的
const std::string kDividend = R"({"venue":"binance_um","symbol":"EWY","kind":"cash_dividend",
    "ex_date":"2026-12-15","treatment":"special_funding","reduce_only_ns":700,"effective_ns":1000,"resume_ns":1060,
    "versions":[{"known_ns":1000,"estimated":false,"amount":"16.08"},
                {"known_ns":500,"estimated":true,"amount":"12.46200000"},
                {"known_ns":900,"estimated":false,"amount":"16.08160000"}]})";
const std::string kSplit = R"("reduce_only_ns":null,"effective_ns":100,"resume_ns":2000,
    "versions":[{"known_ns":10,"estimated":false,"shares_new":8,"shares_old":1}])";

struct Folder {
    fs::path root = fs::temp_directory_path() / ("quant_refdata_" + std::to_string(::getpid()));
    Folder() {
        fs::create_directories(root);
        put("refdata.json", R"({"instruments":[)" + instrument(1, "binance_um", "BTC") + "," +
                                instrument(2, "binance_um", "EWY", kStock) + "," +
                                instrument(3, "other", "EWY", kStock) + "]}");
    }
    ~Folder() { fs::remove_all(root); }
    void put(const char* name, const std::string& text) const {
        std::ofstream(root / name) << text;
    }
    void actions(const std::string& list) const {
        put("corp_actions.json", R"({"through_ns":5000,"actions":[)" + list + "]}");
    }
    std::vector<Instrument> load() const { return load_refdata((root / "refdata.json").string()); }
};

} // namespace

TEST(CorpActions, BelongToOneContractAndAreSortedByWhenThePriceChanges) {
    Folder f;
    f.actions(split("binance_um", "EWY", kSplit) + "," + kDividend + "," +
              split("other", "EWY", kSplit) + "," + split("binance_um", "NOBODY", kSplit));
    const auto list = f.load();
    EXPECT_TRUE(list[0].market.empty());
    EXPECT_EQ(list[0].actions_until_ns, 0); // 不是股票合约，和这份表无关
    EXPECT_TRUE(list[0].actions.empty());

    const Instrument& ewy = list[1];
    EXPECT_EQ(ewy.market, "EQUITY");
    EXPECT_EQ(ewy.actions_until_ns, 5000);
    ASSERT_EQ(ewy.actions.size(), 2u);
    const CorpAction &dividend = ewy.actions[0], &split = ewy.actions[1];
    EXPECT_EQ(dividend.kind, CorpAction::Kind::Dividend); // 拆股停盘更早，但到 2000 才是新的价格
    EXPECT_EQ(dividend.price_ns(), 1000);
    EXPECT_EQ(split.kind, CorpAction::Kind::Split);
    EXPECT_EQ(split.effective_ns, 100);
    EXPECT_EQ(split.price_ns(), 2000);
    EXPECT_EQ(split.versions[0].shares_new, 8);
    ASSERT_EQ(list[2].actions.size(), 1u); // 名字一样、场所不同，不能混
}

TEST(CorpActions, OnlyWhatWasKnownAtTheTime) {
    Folder f;
    f.actions(kDividend);
    const CorpAction a = f.load()[1].actions.at(0);
    EXPECT_EQ(a.known(499), nullptr);
    EXPECT_EQ(a.known(500)->amount, 12'46200000);
    EXPECT_EQ(a.known(899)->amount, 12'46200000);
    EXPECT_EQ(a.known(900)->amount, 16'08160000);
    EXPECT_EQ(a.known(1000)->amount, 16'08160000); // 按写进表里的先后，后面的算数
}

TEST(CorpActions, ReduceOnlyLastsUntilTradingResumes) {
    Folder f;
    f.actions(kDividend + "," + split("binance_um", "EWY", kSplit));
    const auto list = f.load();
    for (const auto& [at, want] : {std::pair{699, false}, {700, true}, {1059, true}, {1060, false}})
        EXPECT_EQ(list[1].reduce_only_at(at), want) << at;
    EXPECT_FALSE(list[1].reduce_only_at(150)); // 拆股那条没写只减仓
    EXPECT_FALSE(list[0].reduce_only_at(800));
}

TEST(CorpActions, NoTableIsNotTheSameAsNothingHappened) {
    Folder f;
    const auto list = f.load();
    EXPECT_EQ(list[1].market, "EQUITY");
    EXPECT_EQ(list[1].actions_until_ns, 0); // 引擎看到 0 会拒绝跑
}

TEST(CorpActions, BadRowsAreRefused) {
    Folder f;
    auto versions = [](const std::string& v) {
        return R"("reduce_only_ns":null,"effective_ns":100,"resume_ns":200,"versions":[)" + v + "]";
    };
    const std::string good = R"({"known_ns":10,"shares_new":8,"shares_old":1})";
    f.actions(split("binance_um", "EWY", versions(good)));
    EXPECT_NO_THROW(f.load());
    std::string money = kDividend, name = kDividend;
    money.replace(money.find("16.08"), 5, "-1");
    name.replace(name.find("cash_dividend"), 13, "rename");
    for (const std::string& bad : {
             split("binance_um", "EWY", versions("")),
             split("binance_um", "EWY",
                   versions(R"({"known_ns":10,"shares_new":0,"shares_old":1})")),
             split("binance_um", "EWY",
                   versions(R"({"known_ns":10.5,"shares_new":8,"shares_old":1})")),
             split("binance_um", "EWY", versions(R"({"known_ns":10,"shares_new":8})")),
             split("binance_um", "EWY",
                   versions(R"({"known_ns":101,"shares_new":8,"shares_old":1})")),
             split("binance_um", "EWY",
                   R"("reduce_only_ns":null,"effective_ns":100,"resume_ns":null,"versions":[)" +
                       good + "]"),
             split("binance_um", "EWY",
                   R"("reduce_only_ns":null,"effective_ns":null,"resume_ns":200,"versions":[)" +
                       good + "]"),
             money,
             name,
         }) {
        f.actions(bad);
        EXPECT_ANY_THROW(f.load()) << bad;
    }
    f.put("corp_actions.json", "{");
    EXPECT_ANY_THROW(f.load());
}

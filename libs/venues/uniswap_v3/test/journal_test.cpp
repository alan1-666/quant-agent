#include "journal.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "quant/evm/keccak.hpp"

using namespace quant;
using namespace quant::venues::uniswap_v3;
namespace fs = std::filesystem;

namespace {

class JournalTest : public testing::Test {
protected:
    fs::path dir, path;
    void SetUp() override {
        dir = fs::path(testing::TempDir()) /
              ("journal-" +
               std::string(testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        path = dir / "a.jsonl";
    }
    void TearDown() override { fs::remove_all(dir); }

    static Pending tx(std::uint64_t cl_id, std::uint64_t nonce, const std::string& hash,
                      bool approve = false) {
        Pending p;
        p.order = {.cl_id = cl_id,
                   .instrument_id = 3,
                   .side = core::Side::Sell,
                   .kind = core::OrderKind::Ioc,
                   .price = 15'000'000,
                   .qty = 77,
                   .reduce_only = false};
        p.approve = approve;
        p.nonce = nonce;
        p.to = evm::Address::parse("0x68b3465833fb72A70ecDF485E0e4C7bD8665Fc45");
        p.data = {1, 2, 3};
        p.gas_limit = 200'000;
        p.deadline_s = 1'800'000'000;
        p.pool_price = 15'100'000;
        p.attempts = {{evm::keccak256(hash), 40, 1}};
        return p;
    }
    std::string text() const {
        std::ifstream in(path);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    void write(const std::string& s) const { std::ofstream(path) << s; }
};

} // namespace

TEST_F(JournalTest, ReopensWithTheSameState) {
    {
        Journal j(path);
        EXPECT_FALSE(j.open());
        Pending p = tx(1, 5, "a", true);
        j.sent(p);
        j.approved(1, 12, {.block = 100, .nonce = 6});
        EXPECT_TRUE(j.open()->attempts.empty());
        p = tx(1, 6, "b");
        p.carried = 12;
        j.sent(p);
        p.attempts.push_back({evm::keccak256("c"), 51, 2});
        j.sent(p);
        EXPECT_EQ(j.open()->attempts.size(), 2U);
    }
    {
        Journal j(path);
        ASSERT_TRUE(j.open());
        const Pending& p = *j.open();
        EXPECT_EQ(p.order.cl_id, 1U);
        EXPECT_EQ(p.order.side, core::Side::Sell);
        EXPECT_EQ(p.order.price, 15'000'000);
        EXPECT_EQ(p.order.qty, 77);
        EXPECT_FALSE(p.approve);
        EXPECT_EQ(p.nonce, 6U);
        EXPECT_EQ(p.data, (evm::Bytes{1, 2, 3}));
        EXPECT_EQ(p.gas_limit, 200'000U);
        EXPECT_EQ(p.deadline_s, 1'800'000'000U);
        EXPECT_EQ(p.pool_price, 15'100'000);
        EXPECT_EQ(p.carried, 12);
        EXPECT_EQ(j.floor().block, 100U);
        EXPECT_EQ(j.floor().nonce, 6U);
        ASSERT_EQ(p.attempts.size(), 2U); // 授权那笔的 nonce 不同，不算同一笔
        EXPECT_EQ(p.attempts[0].hash, evm::keccak256("b"));
        EXPECT_EQ(p.attempts[1].hash, evm::keccak256("c"));
        EXPECT_EQ(p.attempts[1].max_fee, 51U);
        EXPECT_EQ(p.attempts[1].tip, 2U);
        EXPECT_TRUE(j.known(1));
        EXPECT_FALSE(j.ended(1));
        j.end(1, Journal::End::Expired, j.floor());
        j.sent(tx(2, 6, "d"));
        j.end(2, Journal::End::Filled, {.block = 120, .nonce = 7});
    }
    Journal j(path);
    EXPECT_FALSE(j.open());
    EXPECT_EQ(j.ended(1), Journal::End::Expired);
    EXPECT_EQ(j.ended(2), Journal::End::Filled);
    EXPECT_FALSE(j.known(3));
    EXPECT_EQ(j.floor().block, 120U);
    EXPECT_EQ(j.floor().nonce, 7U);
    ASSERT_TRUE(j.expired());
    EXPECT_EQ(j.expired()->attempts.size(), 2U);
    EXPECT_EQ(fs::status(path).permissions(), fs::perms::owner_read | fs::perms::owner_write);
}

TEST_F(JournalTest, DropsTheHalfWrittenLastLineOnly) {
    {
        Journal j(path);
        j.sent(tx(1, 5, "a"));
        j.end(1, Journal::End::Canceled, {});
    }
    const std::string whole = text();
    write(whole + R"({"type":"tx","cl_id":2,"instr)");
    {
        Journal j(path);
        EXPECT_FALSE(j.known(2));
        j.sent(tx(3, 6, "b"));
    }
    EXPECT_EQ(text().substr(0, whole.size()), whole);
    EXPECT_NO_THROW({
        Journal j(path);
        EXPECT_TRUE(j.known(3));
    });

    write("garbage\n" + whole);
    EXPECT_THROW(Journal{path}, std::runtime_error);
    write(whole + R"({"type":"end","cl_id":9,"how":"filled","min_block":1,"min_nonce":1})" +
          "\n"); // 没有这张单
    EXPECT_THROW(Journal{path}, std::runtime_error);
}

TEST_F(JournalTest, OneProcessAtATime) {
    Journal first(path);
    EXPECT_THROW(Journal{path}, std::runtime_error);
    EXPECT_THROW(Journal{(dir / "no" / "such").string()}, std::runtime_error);
}

#include "journal.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

namespace quant::venues::uniswap_v3 {

using nlohmann::json;

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error("流水文件：" + what + "：" + std::strerror(errno));
}

// 写进文件的名字，不能改。顺序和 End 一致。
constexpr std::array kEnds{"filled", "canceled", "rejected", "expired", "not_found", "unclear"};

} // namespace

Journal::Journal(const std::string& path) {
    const bool fresh = !std::filesystem::exists(path);
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd_ < 0)
        fail("打不开");
    try {
        // 两个进程用同一个流水会各发各的，nonce 必然打架
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0)
            fail("别的进程正在用");
        std::string text;
        std::array<char, 65536> buf{};
        for (;;) {
            const ssize_t n = ::read(fd_, buf.data(), buf.size());
            if (n < 0)
                fail("读不了");
            if (n == 0)
                break;
            text.append(buf.data(), static_cast<std::size_t>(n));
        }
        const std::size_t whole = text.rfind('\n') + 1; // 找不到时 npos + 1 正好是 0
        for (std::size_t from = 0; from < whole;) {
            const std::size_t to = text.find('\n', from);
            try {
                load(text.substr(from, to - from));
            } catch (const std::exception& e) {
                throw std::runtime_error("流水文件第 " + std::to_string(from) +
                                         " 字节处的记录坏了：" + e.what());
            }
            from = to + 1;
        }
        size_ = static_cast<std::int64_t>(whole);
        if (whole < text.size() && (::ftruncate(fd_, size_) != 0 || ::fsync(fd_) != 0))
            fail("截不掉没写完的一行");
        if (fresh) { // 新文件的名字也要落盘，不然断电之后整个文件都没了
            const auto dir = std::filesystem::absolute(path).parent_path();
            const int d = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
            const bool ok = d >= 0 && ::fsync(d) == 0;
            if (d >= 0)
                ::close(d);
            if (!ok)
                fail("目录落不了盘");
        }
    } catch (...) {
        ::close(fd_);
        throw;
    }
}

Journal::~Journal() {
    ::close(fd_);
}

void Journal::append(const std::string& text) {
    if (broken_)
        throw JournalError("流水文件：上次写坏了，要重启");
    const std::string line = text + "\n";
    std::size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = ::write(fd_, line.data() + done, line.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += static_cast<std::size_t>(n);
    }
    if (done == line.size() && ::fsync(fd_) == 0) {
        size_ += static_cast<std::int64_t>(line.size());
        load(text); // 内存里的状态只有这一条路能改，和重启后读出来的一定一样
        return;
    }
    const int error = errno;
    // 退回到写之前，不留半行。退不回去就再也不能写了，否则下一行会接在半行后面
    broken_ = ::ftruncate(fd_, size_) != 0;
    throw JournalError(std::string("流水文件写不进去：") + std::strerror(error));
}

void Journal::sent(const Pending& p) {
    const Attempt& a = p.attempts.back();
    append(json{{"type", "tx"},
                {"cl_id", p.order.cl_id},
                {"instrument", p.order.instrument_id},
                {"side", p.order.side == core::Side::Buy ? "buy" : "sell"},
                {"price", p.order.price},
                {"qty", p.order.qty},
                {"approve", p.approve},
                {"nonce", p.nonce},
                {"to", evm::to_hex(p.to.bytes)},
                {"data", evm::to_hex(p.data)},
                {"gas_limit", p.gas_limit},
                {"deadline_s", p.deadline_s},
                {"pool_price", p.pool_price},
                {"carried", p.carried},
                {"max_fee", a.max_fee},
                {"tip", a.tip},
                {"hash", a.hash.hex()}}
               .dump());
}

void Journal::approved(std::uint64_t cl_id, core::Money carried, const Floor& floor) {
    append(json{{"type", "approved"},
                {"cl_id", cl_id},
                {"carried", carried},
                {"min_block", floor.block},
                {"min_nonce", floor.nonce}}
               .dump());
}

void Journal::end(std::uint64_t cl_id, End how, const Floor& floor) {
    append(json{{"type", "end"},
                {"cl_id", cl_id},
                {"how", kEnds.at(static_cast<std::size_t>(how))},
                {"min_block", floor.block},
                {"min_nonce", floor.nonce}}
               .dump());
}

std::optional<Journal::End> Journal::ended(std::uint64_t cl_id) const {
    auto it = orders_.find(cl_id);
    return it == orders_.end() ? std::nullopt : it->second;
}

void Journal::load(const std::string& line) {
    const json j = json::parse(line);
    const auto type = j.at("type").get<std::string>();
    const auto cl_id = j.at("cl_id").get<std::uint64_t>();
    if (type == "tx") {
        Pending p;
        p.order.cl_id = cl_id;
        p.order.instrument_id = j.at("instrument").get<std::uint32_t>();
        p.order.side =
            j.at("side").get<std::string>() == "buy" ? core::Side::Buy : core::Side::Sell;
        p.order.kind = core::OrderKind::Ioc;
        p.order.price = j.at("price").get<std::int64_t>();
        p.order.qty = j.at("qty").get<std::int64_t>();
        p.approve = j.at("approve").get<bool>();
        p.nonce = j.at("nonce").get<std::uint64_t>();
        p.to = evm::Address::parse(j.at("to").get<std::string>());
        p.data = evm::from_hex(j.at("data").get<std::string>());
        p.gas_limit = j.at("gas_limit").get<std::uint64_t>();
        p.deadline_s = j.at("deadline_s").get<std::uint64_t>();
        p.pool_price = j.at("pool_price").get<std::int64_t>();
        p.carried = j.at("carried").get<core::Money>();
        // 同一个 nonce 的第几次报价：前面的哈希都要留着，哪个上链都算数
        if (open_ && open_->order.cl_id == cl_id && open_->nonce == p.nonce)
            p.attempts = open_->attempts;
        p.attempts.push_back({evm::U256::from_hex(j.at("hash").get<std::string>()),
                              j.at("max_fee").get<std::uint64_t>(),
                              j.at("tip").get<std::uint64_t>()});
        orders_.emplace(cl_id, std::nullopt);
        open_ = std::move(p);
        return;
    }
    if (!open_ || open_->order.cl_id != cl_id)
        throw std::runtime_error("结果对不上正在走的那张单");
    const Floor floor{j.at("min_block").get<std::uint64_t>(),
                      j.at("min_nonce").get<std::uint64_t>()};
    if (type == "approved") {
        open_->carried = j.at("carried").get<core::Money>();
        open_->attempts.clear();
        floor_ = floor;
        return;
    }
    if (type != "end")
        throw std::runtime_error("不认识的类型");
    const auto how = j.at("how").get<std::string>();
    const auto it = std::find(kEnds.begin(), kEnds.end(), how);
    if (it == kEnds.end())
        throw std::runtime_error("不认识的结果");
    const auto end = static_cast<End>(it - kEnds.begin());
    orders_[cl_id] = end;
    if (end == End::Expired)
        expired_ = std::move(open_);
    open_.reset();
    floor_ = floor;
}

} // namespace quant::venues::uniswap_v3

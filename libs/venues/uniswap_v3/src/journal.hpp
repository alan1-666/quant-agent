#pragma once

// 内部头：一个钱包的流水文件。每笔交易先记下来、落了盘才发，进程随时死掉，重启后都知道该接着查哪一笔。
//
// 一行一条 JSON，只追加。里面有已签名交易的全部字段和哈希，没有私钥。
// 最后一行没写完（没有换行）说明那笔还没发，截掉；中间的行坏了就拒绝启动，等人来看。

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "quant/core/order.hpp"
#include "quant/evm/types.hpp"

namespace quant::venues::uniswap_v3 {

// 同一笔交易的一次报价。卡住时只提价，别的字段都不变，nonce 相同，所以最多只有一个能上链。
struct Attempt {
    evm::U256 hash;
    std::uint64_t max_fee{}, tip{}; // wei，每单位 gas
};

// 一张单正在走的那笔交易：授权，或者兑换。
struct Pending {
    core::OrderRequest order;
    bool approve = false;
    std::uint64_t nonce{};
    evm::Address to;
    evm::Bytes data;
    std::uint64_t gas_limit{};
    std::uint64_t deadline_s{};    // 按链上的时钟，过了这个时间就不可能再成交
    std::int64_t pool_price{};     // 发之前的池内价格，gas 折成美元用
    core::Money carried{};         // 之前的授权已经花掉的 gas
    std::vector<Attempt> attempts; // 空：授权已经好了，兑换还没发
};

// 我们的交易上链之后，链至少走到了这里。比它旧的节点还没看见那笔交易，说的余额和 nonce 不能信。
struct Floor {
    std::uint64_t block{}, nonce{};
};

// 写不进去。只有这一种会在运行中发生，别的都在启动时。
struct JournalError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Journal {
public:
    enum class End : std::uint8_t {
        Filled,
        Canceled, // 上链了但回滚
        Rejected, // 确定没发出去
        Expired,  // 过了截止时间还没上链。nonce 还没用掉
        NotFound, // nonce 被别的交易占了
        Unclear,  // 上链了，但回执和订单对不上，要人来看
    };

    // 打开并加锁。别的进程正占着、内容坏了、磁盘出错，都抛 std::runtime_error。
    explicit Journal(const std::string& path);
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    // 都是写完并落盘才返回，失败抛 JournalError，这时什么都不能发。
    void sent(const Pending& p); // 记最后一次报价
    void approved(std::uint64_t cl_id, core::Money carried, const Floor& floor);
    void end(std::uint64_t cl_id, End how, const Floor& floor);

    bool known(std::uint64_t cl_id) const { return orders_.contains(cl_id); }
    // 空：没见过，或者还没结束。
    std::optional<End> ended(std::uint64_t cl_id) const;

    // 还没有结果的那一张；启动时用它接着查。
    const std::optional<Pending>& open() const { return open_; }
    // 最近一笔过期的。它的 nonce 还空着，理论上还可能上链（然后回滚），下一笔会顶掉它。
    const std::optional<Pending>& expired() const { return expired_; }
    const Floor& floor() const { return floor_; }

private:
    void append(const std::string& line);
    void load(const std::string& line);

    int fd_ = -1;
    std::int64_t size_ = 0; // 完整的内容有多长
    bool broken_ = false;
    std::unordered_map<std::uint64_t, std::optional<End>> orders_;
    std::optional<Pending> open_, expired_;
    Floor floor_;
};

} // namespace quant::venues::uniswap_v3

#pragma once

// Hyperliquid 的 REST 客户端：签名、发请求、解析。没有订单状态，网关在它上面加状态；
// 独立守护进程直接用它（verify → account、cancel_all、flatten）。
//
// 线程：所有函数和回调都在跑 io_context 的那一个线程上。stop 或析构之后不再有回调。
//
// 结果分四种（Status）。交易类请求：
//   NotSent 和 Refused 可以当作没发生；Unknown 不知道对方收没收到，绝不能重发，要先查单。

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/steady_timer.hpp>

#include "quant/core/histogram.hpp"
#include "quant/evm/sign.hpp"
#include "quant/net/endpoint.hpp"
#include "quant/net/http_client.hpp"
#include "quant/net/rate_limiter.hpp"
#include "quant/venues/hyperliquid/parse.hpp"

namespace quant::venues::hyperliquid {

// 一个交易账户。私钥是 API 钱包的（能下单、不能提币），查账户用的是主账户或子账户的地址。
struct Account {
    std::uint32_t account_id{};
    evm::PrivateKey api_key;
    evm::Address master;
    std::optional<evm::Address> sub_account{}; // 用子账户交易时填；签名仍然是主账户授权的 API 钱包
    std::int64_t leverage{};                   // 交易所那边应当设成的倍数（全仓），对不上就拒绝

    const evm::Address& query_address() const { return sub_account ? *sub_account : master; }
};

enum class Status {
    Ok,
    NotSent, // 一个字节都没写出去
    Refused, // 对方明确拒绝：HTTP 4xx，或者 status = err
    Unknown, // 超时、断线、HTTP 5xx、回答看不懂
};
template <class T> struct Result {
    Status status = Status::Unknown;
    T value{};
    std::string error{}; // 不含请求内容和凭证
    bool ok() const { return status == Status::Ok; }
};
template <class T> using Callback = std::function<void(Result<T>)>;
struct Nothing {};

// 按官方的权重限频。上限是按 IP 算的，所以同一个进程里的所有客户端共用一个。
// 额度不够时排队，撤单在下单前面，查询最后。
class Throttle {
public:
    static constexpr int kMinWeight = 250; // 桶的容量是一半，要装得下最重的一个请求（104）
    static constexpr int kMaxWeight = 1200;
    enum class Priority { Cancel, Order, Info };
    // per_minute 是给这个进程用的权重（官方每个 IP 每分钟 1200）。等待的时间记进 waited。
    Throttle(boost::asio::io_context& io, int per_minute, core::Histogram* waited = nullptr);

    // 轮到时调 job(true)，不用等就当场调。下单等 2 秒、其余等 1 分钟还没轮到，调 job(false)：
    // 排队太久的单价格已经过时，不如不发。
    void run(Priority priority, int weight, std::function<void(bool)> job);
    // 有些接口按返回的条数另外计权重，收到响应才知道。
    void owe(int weight) { debt_ += weight; }
    void on_response(int status, std::string_view retry_after);
    std::uint64_t limited() const { return limited_; } // 被 429、418 挡过几次。别的线程可以读

private:
    struct Job {
        int weight;
        std::int64_t since_ns, give_up_ns;
        std::function<void(bool)> run;
    };
    void pump();
    boost::asio::steady_timer timer_;
    int capacity_;
    net::RateLimiter limiter_;
    std::int64_t debt_ = 0;
    std::atomic<std::uint64_t> limited_{0};
    std::deque<Job> queues_[3];
    core::Histogram* waited_;
};

struct WireOrder {
    std::uint32_t asset{};
    bool buy{};
    std::string price{}, size{}; // wire_number 的写法
    bool reduce_only{};
    bool ioc{}; // 否则只挂单（Alo）
    std::optional<std::uint64_t> cl_id{};
};

struct ClientConfig {
    net::Endpoint api{.host = "api.hyperliquid.xyz"};
    bool mainnet = true; // 签名里要写明，和地址必须是同一个网
};
// 地址和 mainnet 对不上就抛 std::invalid_argument。
void validate(const ClientConfig& config);
// 只记下单。同一条连接上，前一个请求收到回答之后下一个才写得出去，这段排队算在 sign 里。
// 连接刚好断着的时候，重新建连接的时间分不出来，算在 round_trip 里。
struct ClientMetrics {
    core::Histogram sign;       // 收到命令 → 写出去：限频等待、等死人开关、签名、等前一个请求
    core::Histogram round_trip; // 写出去 → 收到结果
};

class Client {
public:
    // account 为空就只能用公开的查询。throttle、account、metrics 要比客户端活得久。
    Client(boost::asio::io_context& io, boost::asio::ssl::context& tls, const ClientConfig& config,
           Throttle& throttle, const Account* account = nullptr, ClientMetrics* metrics = nullptr);

    void stop();

    // ---- 公开 ----
    // 品种表。place 和 cancel 用的 asset 编号从这里来；查账户、全撤、平仓在没有它的时候自己会先拉。
    void load_universe(Callback<Nothing> cb);
    const Universe& universe() const { return universe_; }
    void candles(const core::Instrument& in, std::int64_t from_ms, std::int64_t to_ms,
                 Callback<std::vector<core::Kline>> cb);
    // 结算过的费率：（毫秒，费率）。一次最多 500 条，从 from_ms 数起。
    void funding(const std::string& coin, std::int64_t from_ms,
                 Callback<std::vector<std::pair<std::int64_t, std::int64_t>>> cb);

    // ---- 账户 ----
    // 核对 API 钱包确实是主账户授权的、子账户归主账户、不是统一账户模式、单向持仓、
    // 全仓、杠杆等于配置的倍数，顺带拿到 universe。
    // Refused 是核对不上，重试没有意义；其余状态是没查成，可以再来。
    void verify(std::vector<std::string> coins, Callback<Nothing> cb);
    // 逐仓之类不支持的持仓照样列出来，原因在 Position::problem。
    void account(Callback<AccountSnapshot> cb);
    void order_status(std::uint64_t cl_id, Callback<std::optional<OrderUpdate>> cb);
    // from_ms 起的全部成交，自动翻页，按时间从早到晚。
    void fills_since(std::int64_t from_ms, Callback<std::vector<Fill>> cb);
    void actions_left(Callback<std::int64_t> cb);

    // ---- 交易 ----
    // 过了 expires_ms 才轮到处理的单，交易所自己会拒绝，所以不会有单子很晚才冒出来。
    // before_send 在排队结束、签名之前调一次，返回 false 就不发了（回调是 NotSent）。
    // since_ns 是收到命令的时间（单调钟），只用来算耗时，0 就是现在。
    void place(std::vector<WireOrder> orders, std::int64_t expires_ms, Callback<ExchangeReply> cb,
               std::function<bool()> before_send = {}, std::int64_t since_ns = 0);
    void cancel(std::uint32_t asset, std::uint64_t cl_id, Callback<ExchangeReply> cb);
    // 列出全部永续挂单、撤掉、再列一遍，直到列出来是空的。撤单可以重复做，所以失败了再调就行。
    // 列和撤都按撤单的优先级排队，走撤单那条连接，不会等在 K 线、成交这些查询后面。
    void cancel_all(Callback<Nothing> cb);
    // 交易所侧的定时全撤（死人开关）。空 = 取消定时。
    void schedule_cancel(std::optional<std::int64_t> time_ms, Callback<Nothing> cb);
    // 平掉全部持仓：每个品种一张只减仓的 IOC，保护价是对手价再让 slippage_bps。逐仓的也平。
    // 一个品种一个品种地来，哪个出了问题就跳过，不耽误其余的。
    // 返回平完之后还剩几个持仓，不是 0 就再调；没平成的原因在 error 里，status 是 Ok 时也可能有。
    // 挂着的单要先 cancel_all。
    void flatten(std::int64_t slippage_bps, Callback<std::size_t> cb);

private:
    struct Steps;     // verify 的各个步骤
    struct CancelAll; // 一次 cancel_all 的进度
    struct Flatten;
    // 撤单优先级的查询走撤单那条连接
    template <class T, class F>
    void info(std::string body, int weight, Callback<T> cb, F parse,
              Throttle::Priority priority = Throttle::Priority::Info);
    // 没有品种表就先去拉，拉到了再调 again，拉不到就让 cb 报错。返回 true 表示要等。
    template <class T> bool need_universe(const Callback<T>& cb, std::function<void()> again);
    void exchange(net::HttpClient& http, Throttle::Priority priority, int weight,
                  std::function<std::string(std::uint64_t)> body, Callback<ExchangeReply> cb,
                  std::function<bool()> before_send = {}, std::int64_t since_ns = 0);
    void fills_page(std::int64_t from_ms, std::vector<Fill> got, Callback<std::vector<Fill>> cb);
    std::string user_query(const char* type) const;

    Throttle& throttle_;
    const Account* account_;
    ClientMetrics* metrics_;
    bool mainnet_;
    // 三条连接：查询慢了不挡下单，下单慢了不挡撤单
    net::HttpClient info_, trade_, cancel_;
    AccountParser parser_;
    Universe universe_;
    std::uint64_t last_nonce_ = 0;
    std::int64_t trade_free_ns_ = 0; // 下单那条连接上，前一个请求什么时候有了结果
    std::shared_ptr<int> alive_ = std::make_shared<int>(0); // 排队的任务靠它知道客户端还在不在
};

} // namespace quant::venues::hyperliquid

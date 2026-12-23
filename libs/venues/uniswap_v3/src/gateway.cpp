#include "quant/venues/uniswap_v3/gateway.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include "quant/core/clock.hpp"
#include "quant/evm/types.hpp"
#include "quant/md/bar_sequence.hpp"
#include "quant/md/staleness.hpp"
#include "quant/net/endpoint.hpp"
#include "quant/venues/uniswap_v3/client.hpp"
#include "quant/venues/uniswap_v3/feed.hpp"
#include "rpc.hpp"

namespace quant::venues::uniswap_v3 {

using core::GatewayCmd;
using core::OrderStatus;
using core::RejectReason;

namespace {

constexpr std::int64_t kNs = 1'000'000'000;
constexpr int kReserve = 40;   // 补历史时给下单留的名额，够查一次状态加上跟一会儿回执
constexpr int kResetAfter = 3; // 行情连着这么多次对不上，就从头对

const Config& checked(const Config& c) {
    auto need = [](bool ok, const char* what) {
        if (!ok)
            throw std::invalid_argument(std::string("Uniswap 网关的配置：") + what);
    };
    need(c.market.instruments.size() == 1, "只支持一个池子，要正好给一个品种");
    const core::Instrument& i = c.market.instruments.front();
    core::validate(i);
    need(i.id != 0 && core::venue_from(i.venue) == core::Venue::UniswapV3Arb &&
             i.kind == core::Kind::Spot,
         "品种要是 uniswap_v3_arb 的现货");
    need(c.market.bars_from_ns > 0 && c.market.bars_from_ns % md::kMinuteNs == 0 &&
             c.market.bars_from_ns <= core::utc_now_ns(),
         "bars_from_ns 要是一个已经过去的整分钟");
    need(c.chain_id != 0, "链号不能是 0");
    for (const std::string* a : {&c.pool, &c.router, &c.base, &c.quote})
        need(evm::Address::parse(*a) != evm::Address{}, "合约地址不能全是 0");
    need(c.max_allowance_base > 0 && c.max_allowance_quote > 0 && c.max_gas_fee_wei > 0 &&
             c.max_gas_units > 0 && c.max_funds > 0,
         "各项限额都必须大于 0");
    need(c.confirmations >= 0 && c.confirmations <= 1'000 && c.log_chunk > 0 &&
             c.log_chunk <= 1'000'000,
         "确认块数要在 0 到 1000 之间，分段大小在 1 到 100 万之间");
    for (std::int64_t v : {c.poll_ms, c.request_timeout_ms, c.max_head_lag_s, c.deadline_s,
                           c.receipt_poll_ms, c.resend_after_ms})
        need(v > 0 && v <= 1'000'000'000, "各项时间都必须大于 0，也不能大得离谱");
    need(c.max_bumps >= 0 && c.max_bumps <= 10, "提价次数要在 0 到 10 之间");
    std::set<std::uint32_t> ids;
    for (const Account& a : c.accounts)
        need(ids.insert(a.account_id).second, "账户号重复");
    need(c.accounts.empty() || std::filesystem::is_directory(c.journal_dir),
         "有账户就要给 journal_dir，而且目录要已经存在");
    return c;
}

class UniswapGateway final : public venues::Gateway {
public:
    explicit UniswapGateway(Config config)
        : tls_(net::make_tls_context()), instrument_(checked(config).market.instruments.front()),
          shared_(std::make_shared<Shared>(config.nodes, config.calls_per_second)),
          rpc_(io_, tls_, shared_, config.request_timeout_ms, kReserve),
          feed_({.instrument = instrument_,
                 .pool = config.pool,
                 .bars_from_ns = config.market.bars_from_ns,
                 .confirmations = config.confirmations,
                 .log_chunk = config.log_chunk}) {
        // 同一个钱包配两次，流水文件的锁会拦下来
        for (const Account& a : config.accounts)
            accounts_.push_back(std::make_unique<Worker>(
                io_, a.account_id,
                std::make_unique<Client>(io_, tls_, config, a.account_id, shared_)));
        wipe(config);
        config_ = std::move(config);
    }
    ~UniswapGateway() override { stop(); }
    UniswapGateway(const UniswapGateway&) = delete;
    UniswapGateway& operator=(const UniswapGateway&) = delete;

    core::Venue venue() const override { return core::Venue::UniswapV3Arb; }

    void start(EventSink& sink) override {
        if (sink_)
            throw std::logic_error("网关只能启动一次");
        sink_ = &sink;
        beat();
        const std::uint32_t id = instrument_.id;
        staleness_.emplace(venue(), std::span(&id, 1), core::utc_now_ns());
        spawn(heartbeat());
        spawn(market());
        for (auto& w : accounts_)
            spawn(work(*w));
        thread_ = std::thread([this] { io_.run(); });
    }

    void stop() override {
        if (!thread_.joinable())
            return;
        asio::post(io_, [this] {
            stopping_ = true;
            rpc_.stop();
            for (auto& w : accounts_)
                w->client->stop();
            for (auto& s : signals_)
                s->emit(asio::cancellation_type::terminal);
            guard_.reset();
        });
        thread_.join();
    }

    void send(const GatewayCmd& cmd) override {
        auto it = std::ranges::find(accounts_, cmd.account_id,
                                    [](const auto& w) { return w->account_id; });
        if (it == accounts_.end())
            throw std::invalid_argument("网关里没有账户 " + std::to_string(cmd.account_id));
        post([this, w = it->get(), cmd] { on_command(*w, cmd); });
    }

    void post(std::function<void()> fn) override {
        asio::post(io_, [this, fn = std::move(fn)] {
            if (!stopping_)
                fn();
        });
    }

    std::int64_t heartbeat_ns() const override {
        return heartbeat_ns_.load(std::memory_order_relaxed);
    }

    void write_metrics(std::string& out) const override {
        const std::string labels = "venue=\"" + std::string(core::to_string(venue())) + "\"";
        auto type = [&](const std::string& name, const char* kind) {
            const std::string line = "# TYPE " + name + " " + kind + "\n";
            if (out.find(line) == std::string::npos) // 别的网关可能已经写过
                out += line;
        };
        auto counter = [&](const char* suffix, const std::atomic<std::uint64_t>& v) {
            const std::string name = std::string("quant_gateway_") + suffix;
            type(name, "counter");
            out += name + "{" + labels + "} " + std::to_string(v.load(std::memory_order_relaxed)) +
                   "\n";
        };
        auto histogram = [&](const char* suffix, const core::Histogram& h) {
            const std::string name = std::string("quant_gateway_") + suffix;
            type(name, "histogram");
            h.write_prometheus(out, name, labels);
        };
        const Stats& s = shared_->stats;
        counter("reconnects_total", s.node_switches); // 没有长连接，换节点就是重连
        counter("rate_limited_total", s.rate_limited);
        counter("feed_resets_total", s.resets);
        counter("bar_conflicts_total", s.conflicts);
        histogram("rate_wait_seconds", s.rate_wait);
        histogram("parse_seconds", s.parse);
        histogram("sign_seconds", s.sign);
        histogram("order_round_trip_seconds", s.round_trip);
    }

private:
    struct Queued {
        GatewayCmd cmd;
        std::int64_t since_ns{}; // 单调时钟
    };
    struct Worker {
        std::uint32_t account_id;
        std::unique_ptr<Client> client;
        std::deque<Queued> queue;  // 只有 New 和 Snapshot，一件做完再做下一件
        std::uint64_t current = 0; // 正在做的单
        asio::steady_timer wake;
        Worker(asio::io_context& io, std::uint32_t id, std::unique_ptr<Client> c)
            : account_id(id), client(std::move(c)), wake(io) {}
    };

    void beat() { heartbeat_ns_.store(core::mono_now_ns(), std::memory_order_relaxed); }

    void spawn(asio::awaitable<void> op) {
        signals_.push_back(std::make_unique<asio::cancellation_signal>());
        asio::co_spawn(
            io_, std::move(op),
            asio::bind_cancellation_slot(signals_.back()->slot(), [this](std::exception_ptr e) {
                if (!e || stopping_)
                    return;
                // 预料之外的异常：让进程退出，由外面拉起来重新恢复，不带病运行
                std::rethrow_exception(e);
            }));
    }

    void emit(const core::Msg& msg) { sink_->on_event(msg); }
    void emit(std::vector<core::MdStatus>& statuses) {
        for (const core::MdStatus& s : statuses)
            emit(s);
        statuses.clear();
    }

    // ---- 行情 ----

    asio::awaitable<void> heartbeat() {
        for (;;) {
            beat();
            std::vector<core::MdStatus> statuses;
            staleness_->check(core::utc_now_ns(), statuses);
            emit(statuses);
            co_await sleep_for(1'000);
        }
    }

    void set_connected(bool ok) {
        std::vector<core::MdStatus> statuses;
        staleness_->set_connected(ok, core::utc_now_ns(), statuses);
        emit(statuses);
    }

    asio::awaitable<void> market() {
        for (std::int64_t wait_ms = config_.poll_ms; !ready_;) {
            try {
                co_await check_setup(rpc_, config_);
                ready_ = true;
                for (auto& w : accounts_)
                    w->wake.cancel();
                break;
            } catch (const NodeError& e) {
                rpc_.log(e.what());
            } catch (const SetupError& e) { // 重试多半没有用，但也不值得为它退出进程
                rpc_.log(e.what());
                wait_ms = 30'000;
            }
            co_await sleep_for(wait_ms);
        }
        int bad = 0;
        for (;;) {
            const std::int64_t begin = core::mono_now_ns();
            const Feed::Request request = feed_.request();
            bool reached = false, ok = false;
            std::vector<core::Msg> out;
            try {
                const std::string frame = co_await rpc_.post(request.body, request.calls);
                reached = true;
                const std::int64_t now = core::utc_now_ns();
                if (config_.market.raw)
                    sink_->on_raw(now, static_cast<std::uint32_t>(rpc_.node()), frame);
                const std::int64_t parse_begin = core::mono_now_ns();
                feed_.on_frame(now, frame, out);
                shared_->stats.parse.record(core::mono_now_ns() - parse_begin);
                if (now / kNs - feed_.head_time_s() > config_.max_head_lag_s)
                    throw NodeError("链头太旧：节点落后，或者链停了");
                ok = true;
            } catch (const NodeError& e) {
                rpc_.log(std::string("行情：") + e.what());
            }
            beat();
            if (ok) {
                bad = 0;
                set_connected(true);
            } else {
                ++bad;
                // 每个节点都问过一遍还是不行，才算场所不可用。post 失败时已经挨个试过了
                if (!reached || bad >= static_cast<int>(rpc_.size()))
                    set_connected(false);
                if (reached) {
                    rpc_.next_node();
                    if (bad % kResetAfter == 0) {
                        rpc_.log("行情连着对不上，从头重新对");
                        feed_.reset();
                        shared_->stats.resets.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            publish(out);
            shared_->stats.conflicts.store(feed_.conflicts(), std::memory_order_relaxed);
            const std::int64_t left = config_.poll_ms - (core::mono_now_ns() - begin) / 1'000'000;
            if ((!ok || !feed_.busy()) && left > 0)
                co_await sleep_for(left);
        }
    }

    void publish(const std::vector<core::Msg>& out) {
        std::vector<core::MdStatus> statuses;
        for (const core::Msg& msg : out) {
            emit(msg);
            const std::int64_t now = core::utc_now_ns();
            if (const auto* bbo = std::get_if<core::Bbo>(&msg))
                staleness_->on_bbo(bbo->instrument_id, now, statuses);
            else if (const auto* bar = std::get_if<core::Kline>(&msg))
                staleness_->on_kline(bar->instrument_id, bar->open_time_ns, now, statuses);
            emit(statuses);
        }
    }

    // ---- 下单 ----

    void report(const Worker& w, const core::OrderRequest& o, OrderStatus status,
                RejectReason reason = RejectReason::None) {
        const std::int64_t now = core::utc_now_ns();
        core::Exec e{.recv_ts = now, .account_id = w.account_id, .reserved = 0, .report = {}};
        e.report.ts_ns = now;
        e.report.cl_id = o.cl_id;
        e.report.instrument_id = o.instrument_id;
        e.report.status = status;
        e.report.reason = reason;
        e.report.side = o.side;
        emit(e);
    }

    static auto find_new(Worker& w, std::uint64_t cl_id) {
        return std::ranges::find_if(w.queue, [&](const Queued& q) {
            return q.cmd.kind == GatewayCmd::Kind::New && q.cmd.order.cl_id == cl_id;
        });
    }

    void on_command(Worker& w, const GatewayCmd& cmd) {
        using Kind = GatewayCmd::Kind;
        const core::OrderRequest& o = cmd.order;
        switch (cmd.kind) {
        case Kind::Snapshot:
            // 只答最新的一次：核心等不到会换个编号重新要，旧编号的答了也没用
            std::erase_if(w.queue, [](const Queued& q) { return q.cmd.kind == Kind::Snapshot; });
            [[fallthrough]];
        case Kind::New:
            w.queue.push_back({cmd, core::mono_now_ns()});
            w.wake.cancel();
            return;
        case Kind::Cancel:
            if (auto it = find_new(w, o.cl_id); it != w.queue.end()) {
                const core::OrderRequest order = it->cmd.order;
                w.queue.erase(it);
                report(w, order, OrderStatus::Canceled);
            } else if (!w.client->cancel(o.cl_id)) {
                // 已经发上链的撤不回来。核心收到这个不会改订单的状态，接着等最终的回报
                report(w, o, OrderStatus::Rejected, RejectReason::UnknownOrder);
            }
            return;
        case Kind::CancelAll: {
            std::vector<core::OrderRequest> dropped;
            std::erase_if(w.queue, [&](const Queued& q) {
                if (q.cmd.kind != Kind::New)
                    return false;
                dropped.push_back(q.cmd.order);
                return true;
            });
            for (const core::OrderRequest& order : dropped)
                report(w, order, OrderStatus::Canceled);
            // 正在做的：没签名就撤，签了就等它自己有结果。之后要的快照会排在它后面，
            // 所以核心不会在它还悬着的时候以为撤完了
            w.client->cancel(w.current);
            return;
        }
        case Kind::Query:
            if (find_new(w, o.cl_id) != w.queue.end())
                return; // 还在排队，马上会有回报
            if (const auto answer = w.client->lookup(o))
                emit(*answer);
            return;
        }
    }

    asio::awaitable<void> work(Worker& w) {
        const Client::Report to_sink = [this](const core::Msg& msg) { emit(msg); };
        while (!ready_)
            co_await sleep(w);
        co_await w.client->resume(to_sink);
        for (;;) {
            while (w.queue.empty())
                co_await sleep(w);
            const Queued next = w.queue.front();
            w.queue.pop_front();
            const core::OrderRequest& o = next.cmd.order;
            if (next.cmd.kind == GatewayCmd::Kind::New) {
                if (core::mono_now_ns() - next.since_ns > config_.deadline_s * kNs) {
                    report(w, o, OrderStatus::Rejected); // 排了太久，行情早就变了
                    continue;
                }
                w.current = o.cl_id;
                co_await w.client->execute(o, to_sink);
                w.current = 0;
                continue;
            }
            try {
                snapshot(w, static_cast<std::int64_t>(o.cl_id), co_await w.client->wallet());
            } catch (const NodeError& e) { // 不回。核心等不到会再要
                rpc_.log(std::string("拿不到快照：") + e.what());
            }
        }
    }

    // 睡到有人叫醒。取消（停机）时抛 operation_aborted。
    asio::awaitable<void> sleep(Worker& w) {
        boost::system::error_code woken;
        w.wake.expires_at(asio::steady_timer::time_point::max());
        co_await w.wake.async_wait(asio::redirect_error(asio::use_awaitable, woken));
        if (stopping_)
            throw boost::system::system_error(asio::error::operation_aborted);
    }

    void snapshot(const Worker& w, std::int64_t id, const Wallet& x) {
        const std::int64_t now = core::utc_now_ns();
        // 现货没有未实现盈亏这回事，wallet 和 equity 一样。付 gas 用的 ETH 两边都不算：
        // 核心按 equity 算能买多少，算进去就会多买
        emit(core::AccountState{.exch_ts = x.time_s * kNs,
                                .recv_ts = now,
                                .snapshot_id = id,
                                .account_id = w.account_id,
                                .n_positions = x.position != 0 ? 1U : 0U,
                                .wallet = x.equity,
                                .equity = x.equity,
                                .maint_margin = 0});
        if (x.position != 0)
            emit(core::PositionState{.recv_ts = now,
                                     .snapshot_id = id,
                                     .account_id = w.account_id,
                                     .instrument_id = instrument_.id,
                                     .position = x.position,
                                     .entry_price = 0, // 链上不记成本
                                     .liq_price = 0});
    }

    asio::io_context io_{1};
    asio::executor_work_guard<asio::io_context::executor_type> guard_{io_.get_executor()};
    asio::ssl::context tls_;
    core::Instrument instrument_;
    Config config_;
    std::shared_ptr<Shared> shared_;
    Rpc rpc_; // 行情用的。每个账户另有自己的
    Feed feed_;
    std::vector<std::unique_ptr<Worker>> accounts_;
    std::vector<std::unique_ptr<asio::cancellation_signal>> signals_;
    std::optional<md::Staleness> staleness_;
    EventSink* sink_ = nullptr;
    bool ready_ = false, stopping_ = false; // 只在 io 线程上读写
    std::atomic<std::int64_t> heartbeat_ns_{0};
    std::thread thread_;
};

} // namespace

std::unique_ptr<venues::Gateway> make_gateway(Config config) {
    return std::make_unique<UniswapGateway>(std::move(config));
}

} // namespace quant::venues::uniswap_v3

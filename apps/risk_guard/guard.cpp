#include "guard.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string_view>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "process.hpp"
#include "quant/core/clock.hpp"
#include "quant/evm/types.hpp"

namespace quant::guard {

using core::format_fixed;
using core::kMoneyExp;
using core::kMoneyOne;
using core::Money;
using core::mono_now_ns;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t kSec = 1'000'000'000, kDay = 86'400 * kSec;
constexpr int kConfirm = 2; // 连着几次查询都越线才动手
constexpr int kTries = 5;   // 一轮里最多平这么多次，然后回到外面再撤一遍挂单

std::string money(Money v) {
    return format_fixed(v, kMoneyExp);
}

std::string random_token() {
    std::array<std::uint8_t, 16> bytes{};
    if (::RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
        throw std::runtime_error("取不到随机数，生成不了 reset 的口令");
    return evm::to_hex(bytes);
}

// 协程里冒出来的异常都是没料到的：让它从 io.run 抛出去，进程退出重启，锁还在。
void rethrow(std::exception_ptr e) {
    if (e)
        std::rethrow_exception(e);
}

} // namespace

class Account {
public:
    Account(Guard& guard, const AccountConfig& config, std::unique_ptr<Venue> venue)
        : guard_(guard), config_(config), venue_(std::move(venue)),
          mark_(guard.marks_[config.id]), // map 里的元素不会搬家
          timer_(guard.io_), band_(config.band) {}

    std::uint32_t id() const { return config_.id; }
    bool locked() const { return mark_.tripped && !guard_.dry_run_; }

    asio::awaitable<void> run() {
        if (locked())
            say("启动时就锁着，接着清：" + mark_.reason);
        for (;;) {
            if (!locked() && co_await look() && !locked())
                judge();
            if (locked())
                co_await clean();
            if (seen_ && !checking_ && mono_now_ns() >= next_check_) {
                checking_ = true;
                asio::co_spawn(guard_.io_, check(), rethrow);
            }
            if (!std::exchange(woken_, false)) {
                timer_.expires_after(guard_.config_.interval);
                boost::system::error_code ec; // 被 wake 提前叫醒
                co_await timer_.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                woken_ = false;
            }
        }
    }

    // 先锁住、存盘，再动作。存不进去也照样动手，内存里是锁着的，盘上的之后再补。
    void trip(const std::string& why) {
        if (mark_.tripped)
            return;
        mark_.tripped = true;
        mark_.reason = why;
        mark_.tripped_ns = core::utc_now_ns();
        band_ = config_.band;
        clean_ = told_ = false;
        const bool saved = guard_.save();
        say("【触发】" + why + "。锁住，撤单、平仓" + (saved ? "" : "（没能存盘，重启会忘掉）"));
        tell_trader();
    }

    // 盘上的锁没解开就不算解开，否则重启之后又锁上了，人却不知道。
    bool reset() {
        const Mark old = std::exchange(mark_, Mark{});
        if (!guard_.save()) {
            mark_ = old;
            return false;
        }
        candidate_ = 0;
        breaches_ = 0;
        if (old.tripped)
            venue_->halt();
        say("人工 reset：" + std::string(old.tripped ? "解锁，" : "") + "参照点重新算");
        return true;
    }

    // 不等下一个间隔，马上走一轮。正在等一个查询的回答时，要先等到它。
    void wake() {
        woken_ = true;
        timer_.cancel();
    }

    // 每秒一次。查询卡住的时候，上面的协程在等，要靠这里发现。
    void tick(std::int64_t now) {
        const std::int64_t patience = std::chrono::nanoseconds(guard_.config_.patience).count();
        if (waiting_since_ != 0 && now - waiting_since_ >= patience) {
            waiting_since_ = now; // 请求没有取消，交易所通了还会回来
            failed("交易所一直没有回答");
        }
        // 一直查不到就越报越重：30 秒、2 分钟、10 分钟，之后每 10 分钟一次。
        // 间隔配得长，两次成功之间本来就隔这么久，第一级要让开它
        const std::int64_t every = std::chrono::nanoseconds(guard_.config_.interval).count();
        const std::int64_t due = level_ == 0   ? std::max(2 * patience, every + patience)
                                 : level_ == 1 ? 8 * patience
                                               : (level_ - 1) * 40 * patience;
        if (now - last_ok_ < due)
            return;
        say((++level_ == 1 ? "【告警】" : "【严重告警】") +
            std::to_string((now - last_ok_) / kSec) + " 秒没有查到账户了，这段时间没有保护：" +
            error_);
    }

    json state() const {
        json positions = json::array();
        for (const Position& p : view_.positions)
            positions.push_back(
                {{"symbol", p.symbol}, {"qty", p.qty}, {"notional", money(p.notional)}});
        return {{"account_id", id()},
                {"venue", core::to_string(config_.venue)},
                {"ok", ok_},
                {"error", error_},
                {"last_ok_age_seconds",
                 seen_ ? json((mono_now_ns() - last_ok_) / kSec) : json(nullptr)},
                {"check_error", checked_ ? check_error_ : "还没有核对过"},
                {"equity", seen_ ? json(money(view_.equity)) : json(nullptr)},
                {"day_start", mark_.day_start > 0 ? json(money(mark_.day_start)) : json(nullptr)},
                {"day", mark_.day},
                {"day_loss_ratio", money(loss_ratio())},
                {"tripped", mark_.tripped},
                {"reason", mark_.reason},
                {"tripped_ns", mark_.tripped_ns},
                {"price_band", money(band_)},
                {"positions", positions}};
    }

    // 指标：{名字，类型，值}。值是空的就不输出，比输出一个 0 更不容易看错。
    struct Metric {
        const char *name, *type;
        std::string value;
    };
    std::vector<Metric> metrics(std::int64_t now) const {
        return {{"account_ok", "gauge", ok_ ? "1" : "0"},
                {"last_ok_age_seconds", "gauge",
                 seen_ ? std::to_string((now - last_ok_) / kSec) : "+Inf"},
                {"query_failures_total", "counter", std::to_string(query_failures_)},
                {"check_ok", "gauge",
                 !checked_              ? ""
                 : check_error_.empty() ? "1"
                                        : "0"},
                {"equity", "gauge", seen_ ? money(view_.equity) : ""},
                {"day_start_equity", "gauge", mark_.day_start > 0 ? money(mark_.day_start) : ""},
                {"day_loss_ratio", "gauge", seen_ ? money(loss_ratio()) : ""},
                {"tripped", "gauge", mark_.tripped ? "1" : "0"},
                {"open_positions", "gauge", seen_ ? std::to_string(view_.positions.size()) : ""},
                {"flatten_failures_total", "counter", std::to_string(flatten_failures_)}};
    }

private:
    void say(const std::string& text) const {
        app::log("guard", "账户 " + std::to_string(id()) + " " + text);
    }

    // 尽力而为：trader 可能已经死了，也可能正是它出了问题。不等结果，不影响后面。
    // 没通知到的，锁着的每一轮再试：它要是还活着、还在补仓，停不下来就会一直对着下单。
    void tell_trader() {
        if (std::exchange(telling_, true))
            return;
        guard_.trader_.request(
            {.method = "POST",
             .target = "/cmd",
             .headers = {{"Content-Type", "application/json"}},
             .body = json{{"cmd", "halt"}, {"scope", "account:" + std::to_string(id())}}.dump(),
             .timeout = 2s},
            [this](const net::HttpResponse& r) {
                telling_ = false;
                told_ = r.outcome == net::Outcome::Ok && r.status == 200;
                const std::string why = told_             ? ""
                                        : r.error.empty() ? "HTTP " + std::to_string(r.status)
                                                          : r.error;
                if (told_)
                    say("已让 trader 停掉这个账户");
                else if (why != trader_error_) // 一样的原因不重复写
                    say("让 trader 停掉这个账户没成功，下一轮再试：" + why);
                trader_error_ = why;
            });
    }

    // ---- 查 ----

    asio::awaitable<bool> look() {
        waiting_since_ = mono_now_ns();
        std::string why;
        try {
            view_ = co_await venue_->look();
        } catch (const std::exception& e) {
            why = e.what();
        }
        waiting_since_ = 0;
        if (!why.empty()) {
            failed(why);
            co_return false;
        }
        const std::int64_t now = mono_now_ns();
        if (!ok_ && seen_)
            say("查询恢复，中断了 " + std::to_string((now - last_ok_) / kSec) + " 秒");
        ok_ = seen_ = true;
        error_.clear();
        level_ = 0;
        last_ok_ = now;
        co_return true;
    }
    void failed(const std::string& why) {
        ++query_failures_;
        if (ok_ || error_ != why)
            say("查账户失败：" + why);
        ok_ = false;
        error_ = why;
    }

    asio::awaitable<void> check() {
        std::string why;
        try {
            co_await venue_->check();
        } catch (const std::exception& e) {
            why = e.what();
        }
        if (why != check_error_ || !checked_)
            say(why.empty() ? "核对通过，需要时动得了手"
                            : "【告警】核对没通过，真出事时可能平不了：" + why);
        check_error_ = why;
        checking_ = false;
        checked_ = true;
        const std::int64_t again = std::chrono::nanoseconds(guard_.config_.recheck).count();
        next_check_ = mono_now_ns() + (why.empty() ? 60 : 1) * again;
    }

    // ---- 判断 ----

    // 当天亏了多少，10^-8。赚了是负数。参照点小到只剩零头时算出来会很大，截住，不能溢出。
    std::int64_t loss_ratio() const {
        if (mark_.day_start <= 0 || !seen_)
            return 0;
        const __int128 loss = static_cast<__int128>(mark_.day_start) - view_.equity;
        constexpr __int128 kCap = static_cast<__int128>(kMoneyOne) * 1'000'000;
        return static_cast<std::int64_t>(
            std::clamp(loss * kMoneyOne / mark_.day_start, -kCap, kCap));
    }

    void judge() {
        const std::int64_t today = view_.time_ns / kDay;
        // 只往前换，交易所的钟偶尔退回几秒也不会换回昨天。
        // 一次读数可能是坏的：参照点取高了，之后正常的权益都像亏了；取低了，真亏了看不出来。
        // 所以相邻两次差不多（差距不到触发线的一半）才认，认的是前一次。认下来之前沿用昨天的。
        if (view_.equity > 0 && (mark_.day_start == 0 || today > mark_.day)) {
            const __int128 gap =
                view_.equity > candidate_ ? view_.equity - candidate_ : candidate_ - view_.equity;
            if (candidate_ > 0 &&
                gap * 2 * kMoneyOne <= static_cast<__int128>(candidate_) * config_.day_loss) {
                mark_.day = today;
                mark_.day_start = std::exchange(candidate_, 0);
                guard_.save();
                say("当日参照点 " + money(mark_.day_start));
            } else {
                candidate_ = view_.equity;
            }
        }
        const std::string why = breach(today);
        if (guard_.dry_run_)
            say("权益 " + money(view_.equity) + "，参照点 " + money(mark_.day_start) +
                "，当日亏损 " + money(loss_ratio()) + "，持仓 " + holdings() +
                (why.empty() ? "" : "。越线：" + why + "。演练，不动手"));
        if (why.empty()) {
            breaches_ = 0;
            return;
        }
        if (guard_.dry_run_)
            return;
        // 标记价跳一下又回来，权益也会跟着跳。真亏了，下一次查还是亏的
        if (++breaches_ < kConfirm)
            say("越线一次，下一次还越线就动手：" + why);
        else
            trip(why);
    }

    std::string breach(std::int64_t today) const {
        // 停了几天再启动，几天前的参照点不能用，等新的
        if (mark_.day_start > 0 && today - mark_.day <= 1 && loss_ratio() >= config_.day_loss)
            return "当日亏损 " + money(loss_ratio()) + "，从 " + money(mark_.day_start) + " 到 " +
                   money(view_.equity);
        Money total = 0;
        for (const Position& p : view_.positions) {
            if (!config_.symbols.contains(p.symbol))
                return "持有白名单之外的 " + p.symbol;
            total += p.notional;
        }
        if (total > config_.max_exposure)
            return "持仓市值 " + money(total) + " 超过上限 " + money(config_.max_exposure);
        return "";
    }

    std::string holdings() const {
        std::string out;
        for (const Position& p : view_.positions)
            out += (out.empty() ? "" : "、") + p.symbol + " " + (p.qty.empty() ? "?" : p.qty);
        return out.empty() ? "空" : out;
    }

    // ---- 清 ----

    // 锁着时的一轮：撤单，然后看、平、再看，直到空仓。对手单不够、没平完，价格带就翻倍，到上限为止；
    // 单子没进撮合的不翻，照原来的带再试。试够几次还有剩的，这一轮先到这里，下一轮接着来。
    asio::awaitable<void> clean() {
        if (!told_)
            tell_trader();
        std::string left;
        try {
            co_await venue_->cancel_all(clean_);
        } catch (const std::exception& e) {
            left = e.what();
        }
        if (!left.empty() && locked()) // 撤不掉也照样平仓
            say("【告警】挂单没有撤干净：" + left);
        Flattened last;
        for (int tries = 0;; ++tries) {
            if (tries > 0)
                co_await sleep_for(guard_.config_.retry);
            if (!co_await look() || !locked())
                co_return;
            if (view_.positions.empty()) {
                band_ = config_.band;
                if (left.empty() && !std::exchange(clean_, true))
                    say("没有挂单也没有持仓了。锁着，等人工 reset");
                co_return;
            }
            if (std::exchange(clean_, false)) {
                say("【告警】锁着的时候又有了持仓：" + holdings() + "。再清一遍");
                tell_trader();
            }
            if (tries > 0) {
                ++flatten_failures_;
                say("【告警】平仓之后还剩 " + holdings() + "，价格带 " + money(band_) +
                    (last.why.empty() ? "" : "：" + last.why));
                if (last.thin)
                    band_ = std::min(band_ * 2, config_.band_max);
                if (tries == kTries) {
                    told_ = false; // 一直清不完，也许是它停下之后又被放开了，再说一次
                    co_return;
                }
            }
            try {
                last = co_await venue_->flatten(band_);
            } catch (const std::exception& e) {
                last = {.why = e.what()};
            }
        }
    }

    Guard& guard_;
    const AccountConfig& config_;
    std::unique_ptr<Venue> venue_;
    Mark& mark_;
    asio::steady_timer timer_;
    bool woken_ = false;

    View view_;
    bool seen_ = false; // 查到过
    bool ok_ = false;   // 最近一次查询成功
    std::string error_ = "还没有查成功过";
    std::int64_t last_ok_ = mono_now_ns(), waiting_since_ = 0;
    std::uint64_t query_failures_ = 0;
    std::int64_t level_ = 0; // 告警升到第几级了

    bool checking_ = false, checked_ = false;
    std::string check_error_;
    std::int64_t next_check_ = 0;

    Money candidate_ = 0; // 新一天的参照点，等下一次查询确认
    int breaches_ = 0;

    std::int64_t band_;
    bool clean_ = false;                  // 锁住之后已经清干净过
    bool telling_ = false, told_ = false; // 正在通知 trader；它答应停了
    std::string trader_error_;
    std::uint64_t flatten_failures_ = 0;
};

// ---- 进程级 ----

Guard::Guard(asio::io_context& io, asio::ssl::context& tls, Config config,
             std::vector<std::unique_ptr<Venue>> venues, Marks marks, bool dry_run)
    : io_(io), config_(std::move(config)), dry_run_(dry_run),
      path_(config_.state_dir + "/state.json"), marks_(std::move(marks)), token_(random_token()),
      start_ns_(core::utc_now_ns()),
      trader_(io, tls, {.host = "127.0.0.1", .port = config_.trader_port, .tls = false}) {
    for (std::size_t i = 0; i < config_.accounts.size(); ++i)
        accounts_.push_back(
            std::make_unique<Account>(*this, config_.accounts[i], std::move(venues.at(i))));
    if (dry_run_)
        return;
    std::filesystem::create_directories(config_.state_dir);
    http_.emplace(io_, config_.port,
                  app::LocalHttp::Handlers{
                      .metrics = [this] { return metrics(); },
                      .state = [this] { return state(); },
                      .command = [this](const std::string& body) { return command(body); }});
}

Guard::~Guard() = default;

std::uint16_t Guard::port() const {
    return http_.value().port();
}

void Guard::start() {
    for (const auto& a : accounts_)
        asio::co_spawn(io_, a->run(), rethrow);
    asio::co_spawn(io_, every_second(), rethrow);
    if (dry_run_)
        return;
    save(); // 现在就试一次，盘有问题一启动就能看到
    http_->start();
    app::notify_systemd("READY=1");
}

asio::awaitable<void> Guard::every_second() {
    for (;;) {
        if (!dry_run_)
            app::notify_systemd("WATCHDOG=1"); // 事件循环还在转。查不查得到账户看指标
        for (const auto& a : accounts_)
            a->tick(mono_now_ns());
        if (save_failing_)
            save();
        co_await sleep_for(1s);
    }
}

bool Guard::save() {
    if (dry_run_)
        return true;
    try {
        app::write_atomically(path_, to_json(marks_)); // 锁比口令要紧，先写它
        if (!token_saved_)
            app::write_atomically(config_.state_dir + "/reset_token", token_ + "\n");
        token_saved_ = true;
        if (std::exchange(save_failing_, false))
            app::log("guard", "存盘恢复了");
        return true;
    } catch (const std::exception& e) {
        // 不退出：退出就真的没有保护了
        if (!std::exchange(save_failing_, true))
            app::log("guard", std::string("【告警】存不了盘，重启会忘掉锁和参照点：") + e.what());
        return false;
    }
}

void run_or_exit(asio::io_context& io) {
    try {
        io.run();
    } catch (const std::exception& e) {
        app::fatal("main", e.what());
    }
}

std::pair<unsigned, std::string> Guard::command(const std::string& body) {
    const auto refuse = [](unsigned status, const std::string& why) {
        return std::pair{status, json{{"error", why}}.dump() + "\n"};
    };
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("cmd") || !j.contains("scope") || !j["cmd"].is_string() ||
        !j["scope"].is_string())
        return refuse(400, "正文要写成 {\"cmd\":\"trip\",\"scope\":\"account:101\"}");
    const bool trip = j["cmd"] == "trip";
    if (!trip && j["cmd"] != "reset")
        return refuse(400, "cmd 只能是 trip 或 reset");
    if (!trip) {
        const json given = j.value("token", json());
        const std::string token = given.is_string() ? given.get<std::string>() : "";
        if (token.size() != token_.size() ||
            ::CRYPTO_memcmp(token.data(), token_.data(), token_.size()) != 0)
            return refuse(403, "reset 要带口令，在 " + config_.state_dir +
                                   "/reset_token 里，只有 root 和守护自己读得到。什么都没做");
    }
    if (j.size() != (trip ? 2 : 3))
        return refuse(400, "有不认识的字段。什么都没做");
    const std::string scope = j["scope"];
    std::vector<Account*> chosen;
    for (const auto& a : accounts_)
        if (scope == "all" || scope == "account:" + std::to_string(a->id()))
            chosen.push_back(a.get());
    if (chosen.empty())
        return refuse(400, "scope 要写成 all 或 account:<号>，而且这个账户要在配置里。什么都没做");
    for (Account* a : chosen) {
        if (trip)
            a->trip("人工命令");
        else if (!a->reset())
            return refuse(500, "存不了盘，账户 " + std::to_string(a->id()) + " 没有解开");
        a->wake();
    }
    if (trip && save_failing_)
        return refuse(500, "已经触发，正在平仓，但是存不了盘：重启会忘掉这把锁");
    return {200, json{{"ok", true}}.dump() + "\n"};
}

std::string Guard::metrics() const {
    const std::string prefix = "quant_guard_";
    std::string out;
    const auto type = [&](const std::string& name, const char* kind) {
        out += "# TYPE " + prefix + name + " " + kind + "\n" + prefix + name;
    };
    type("start_time_seconds", "gauge");
    out += " " + std::to_string(start_ns_ / kSec) + "\n";
    type("state_save_failing", "gauge");
    out += save_failing_ ? " 1\n" : " 0\n";
    std::vector<std::pair<std::uint32_t, std::vector<Account::Metric>>> rows;
    for (const auto& a : accounts_)
        rows.emplace_back(a->id(), a->metrics(mono_now_ns()));
    // 同一个名字的几行要挨着
    for (std::size_t i = 0; i < rows.front().second.size(); ++i) {
        const Account::Metric& m = rows.front().second[i];
        out += "# TYPE " + prefix + m.name + " " + m.type + "\n";
        for (const auto& [id, list] : rows)
            if (!list[i].value.empty())
                out += prefix + m.name + "{account=\"" + std::to_string(id) + "\"} " +
                       list[i].value + "\n";
    }
    return out;
}

std::string Guard::state() const {
    json accounts = json::array();
    for (const auto& a : accounts_)
        accounts.push_back(a->state());
    // 报错里可能有交易所的原文，被截断的汉字也要能输出
    return json{{"start_ns", start_ns_},
                {"now_ns", core::utc_now_ns()},
                {"state_save_failing", save_failing_},
                {"accounts", accounts}}
               .dump(2, ' ', false, json::error_handler_t::replace) +
           "\n";
}

} // namespace quant::guard

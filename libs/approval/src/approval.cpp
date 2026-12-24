#include "quant/approval/approval.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

namespace quant::approval {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;
using Bytes = std::vector<std::uint8_t>;

constexpr std::size_t kManifestMax = 64 << 10;
constexpr std::size_t kApprovalMax = 16 << 10;
// 种子策略只有几十 KB。这只是第一道：几百 KB 的模块也能编上十几秒，见 apps/trader/trial_compile.hpp
constexpr std::size_t kWasmMax = 1 << 20;
constexpr std::int64_t kIdMax = std::numeric_limits<std::int32_t>::max(); // 库里的列是 integer
constexpr std::string_view kPurpose = "quant-strategy-approval";

struct Fd {
    int fd;
    explicit Fd(int f) : fd(f) {}
    ~Fd() {
        if (fd >= 0)
            ::close(fd);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

[[noreturn]] void reject(const std::string& why) {
    throw Rejected(why);
}

// 只认最普通的十进制正整数：没有符号、没有前导 0。
std::optional<std::int64_t> number(std::string_view s) {
    std::int64_t v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty() || s[0] < '1' || s[0] > '9')
        return std::nullopt;
    return v;
}

// 读策略目录里的一个文件。不跟符号链接，只认普通文件；先看大小再读，读的时候也封顶。
// 文件不存在返回空。
std::optional<Bytes> read_file(int dir, const char* name, std::size_t max) {
    // O_NONBLOCK：万一是个管道，打开时不会卡住
    Fd f(::openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (f.fd < 0) {
        if (errno == ENOENT)
            return std::nullopt;
        reject(std::string(name) + (errno == ELOOP
                                        ? " 是符号链接"
                                        : " 打不开：" + std::system_category().message(errno)));
    }
    struct stat st{};
    if (::fstat(f.fd, &st) != 0 || !S_ISREG(st.st_mode))
        reject(std::string(name) + " 不是普通文件");
    Bytes out;
    std::array<std::uint8_t, 16384> buf;
    while (true) {
        if (static_cast<std::uint64_t>(st.st_size) > max || out.size() > max)
            reject(std::string(name) + " 超过 " + std::to_string(max) + " 字节");
        ssize_t n = ::read(f.fd, buf.data(), buf.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            reject(std::string(name) + " 读不出来：" + std::system_category().message(errno));
        if (n == 0)
            return out;
        out.insert(out.end(), buf.begin(), buf.begin() + n);
    }
}

std::string hex(std::span<const std::uint8_t> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

// 长度不是恰好 N 字节，或者有别的字符，返回空。
template <std::size_t N> std::optional<std::array<std::uint8_t, N>> unhex(std::string_view s) {
    std::array<std::uint8_t, N> out;
    if (s.size() != 2 * N)
        return std::nullopt;
    for (std::size_t i = 0; i < N; ++i) {
        auto [end, ec] = std::from_chars(s.data() + 2 * i, s.data() + 2 * i + 2, out[i], 16);
        if (ec != std::errc{} || end != s.data() + 2 * i + 2)
            return std::nullopt;
    }
    return out;
}

std::string sha256(std::span<const std::uint8_t> data) {
    std::array<std::uint8_t, 32> out;
    unsigned len = 0;
    if (EVP_Digest(data.data(), data.size(), out.data(), &len, EVP_sha256(), nullptr) != 1 ||
        len != out.size())
        reject("OpenSSL 算不了 sha256");
    return hex(out);
}

bool verify(const std::array<std::uint8_t, 32>& key, std::string_view message,
            const std::array<std::uint8_t, 64>& signature) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key.data(), key.size()),
        &EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    return pkey && ctx &&
           EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) == 1 &&
           EVP_DigestVerify(ctx.get(), signature.data(), signature.size(),
                            reinterpret_cast<const unsigned char*>(message.data()),
                            message.size()) == 1;
}

json parse(std::string_view text, const char* what) {
    json doc = json::parse(text, nullptr, false);
    if (!doc.is_object())
        reject(std::string(what) + " 不是完整的 JSON 对象，可能被截断了");
    return doc;
}

// 1 到 max 之间的整数。写成 1.0、"1" 或者超范围都不认。
std::int64_t integer(const json& doc, const char* key,
                     std::int64_t max = std::numeric_limits<std::int64_t>::max()) {
    auto it = doc.find(key);
    if (it == doc.end() || !it->is_number_unsigned() || it->get<std::uint64_t>() == 0 ||
        it->get<std::uint64_t>() > static_cast<std::uint64_t>(max))
        reject(std::string(key) + " 缺了，或者不是合法的正整数");
    return static_cast<std::int64_t>(it->get<std::uint64_t>());
}

std::string text(const json& doc, const char* key) {
    auto it = doc.find(key);
    if (it == doc.end() || !it->is_string())
        reject(std::string(key) + " 缺了，或者不是字符串");
    return it->get<std::string>();
}

std::string_view as_text(const Bytes& b) {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

// 核对签名，把签发和过期的时间填进 s。stage 是清单里的写法。
void check_approval(const fs::path& root, int dir, const std::string& stage, const Policy& policy,
                    std::int64_t now_ns, Strategy& s) {
    auto file = read_file(dir, "approval.json", kApprovalMax);
    if (!file)
        reject("没有签名（缺 approval.json），不能进实盘");
    json outer = parse(as_text(*file), "approval.json");
    std::string payload = text(outer, "payload"), key_id = text(outer, "key_id");
    auto signature = unhex<64>(text(outer, "signature"));
    if (!signature)
        reject("签名不是 64 字节的十六进制");

    const std::array<std::uint8_t, 32>* key = nullptr;
    std::vector<std::array<std::uint8_t, 32>> keys;
    for (const auto& k : policy.public_keys) {
        auto raw = unhex<32>(k);
        if (!raw)
            reject("交易机配置里的公钥不是 32 字节的十六进制");
        keys.push_back(*raw);
    }
    for (const auto& k : keys)
        if (sha256(k).substr(0, 16) == key_id)
            key = &k;
    if (!key)
        reject("不认识签名用的公钥 " + key_id.substr(0, 16));
    if (!verify(*key, payload, *signature))
        reject("签名验不过：签名或被签的内容被改过");

    // 到这里 payload 才可信，才去解析它。
    json p = parse(payload, "被签的内容");
    if (text(p, "purpose") != kPurpose || integer(p, "version") != 1)
        reject("签的不是策略批准，或者格式版本不认识");
    if (text(p, "sha256") != s.sha256)
        reject("签名和 .wasm 对不上：批准的是另一个模块");
    if (text(p, "stage") != stage)
        reject("批准的阶段是 " + text(p, "stage") + "，清单写的是 " + stage);
    if (integer(p, "strategy_id") != s.strategy_id)
        reject("批准的不是这个策略号");
    if (integer(p, "account_id") != s.account_id)
        reject("批准的不是这个账户");
    if (s.capital > integer(p, "max_capital"))
        reject("清单里的资金超过批准的上限");
    if (s.leverage_bp > integer(p, "max_leverage_bp"))
        reject("清单里的杠杆超过批准的上限");
    s.issued_at_ns = integer(p, "issued_at_ns");
    s.expires_at_ns = integer(p, "expires_at_ns");
    if (s.issued_at_ns > now_ns)
        reject("签发时间在将来，两台机器的时钟可能不一致");
    if (s.expires_at_ns <= now_ns)
        reject("批准已经过期，要重新批准");
    if (s.issued_at_ns <= last_demotion(root, s.strategy_id))
        reject("签名早于最近一次降级，要重新批准");
}

} // namespace

std::vector<std::string> list(const fs::path& root) {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(root / "strategies.d"))
        if (auto name = e.path().filename().string(); name[0] != '.')
            out.push_back(std::move(name));
    std::ranges::sort(out);
    return out;
}

Strategy load(const fs::path& root, std::string_view name, const Policy& policy,
              std::int64_t now_ns) {
    // 目录名只能是数字，所以拼不出 ../ 这样的路径。
    auto id = number(name);
    if (!id || *id > kIdMax)
        reject("策略目录名必须是策略号");
    fs::path path = root / "strategies.d" / std::string(name);
    // 三个文件都从这一个目录句柄读：pull.py 中途换掉目录，读到的也还是同一套。
    Fd dir(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (dir.fd < 0)
        reject("策略目录打不开，或者是符号链接：" + std::system_category().message(errno));

    auto file = read_file(dir.fd, "manifest.json", kManifestMax);
    if (!file)
        reject("缺 manifest.json");
    json m = parse(as_text(*file), "manifest.json");
    Strategy s;
    s.candidate_id = static_cast<std::uint64_t>(integer(m, "candidate_id"));
    s.strategy_id = static_cast<std::uint32_t>(integer(m, "strategy_id", kIdMax));
    s.account_id = static_cast<std::uint32_t>(integer(m, "account_id", kIdMax));
    s.capital = integer(m, "capital");
    s.leverage_bp = integer(m, "leverage_bp");
    s.sha256 = text(m, "sha256");
    auto ids = m.find("instruments");
    if (ids == m.end() || !ids->is_array() || ids->empty())
        reject("instruments 缺了，或者不是非空的数组");
    for (const auto& i : *ids) {
        if (!i.is_number_unsigned() || i.get<std::uint64_t>() == 0 ||
            i.get<std::uint64_t>() > static_cast<std::uint64_t>(kIdMax))
            reject("instruments 里有不合法的品种编号");
        s.instruments.push_back(i.get<std::uint32_t>());
    }
    if (s.strategy_id != *id)
        reject("清单里的策略号和目录名不一致");

    std::string stage = text(m, "stage"), mode_text = text(m, "mode");
    if (stage == "PAPER")
        s.stage = Stage::Paper;
    else if (stage == "LIVE_SMALL")
        s.stage = Stage::LiveSmall;
    else if (stage == "LIVE")
        s.stage = Stage::Live;
    else
        reject("不认识的阶段 " + stage.substr(0, 32));
    if (mode_text != "paper" && mode_text != "live")
        reject("mode 只能是 paper 或 live");
    Mode mode = mode_text == "live" ? Mode::Live : Mode::Paper;
    if ((s.stage == Stage::Paper) != (mode == Mode::Paper))
        reject("阶段 " + stage + " 不能用 " + mode_text + " 模式");
    // 账户是模拟还是实盘以本机配置为准。只看清单的话，把实盘账户写成模拟就能绕过签名。
    auto account = policy.accounts.find(s.account_id);
    if (account == policy.accounts.end())
        reject("这台机器上没有账户 " + std::to_string(s.account_id));
    if (account->second != mode)
        reject("账户 " + std::to_string(s.account_id) + " 在本机配置里不是 " + mode_text + " 账户");

    auto wasm = read_file(dir.fd, "strategy.wasm", kWasmMax);
    if (!wasm)
        reject("缺 strategy.wasm");
    s.wasm = std::move(*wasm);
    if (sha256(s.wasm) != s.sha256)
        reject(".wasm 的 sha256 和清单对不上");
    if (mode == Mode::Live)
        check_approval(root, dir.fd, stage, policy, now_ns, s);
    return s;
}

void record_demotion(const fs::path& root, std::uint32_t strategy_id, std::int64_t ts_ns) {
    if (strategy_id == 0 || ts_ns <= 0)
        throw std::invalid_argument("降级记录的策略号和时间都要大于 0");
    fs::path dir = root / "demotions";
    auto name = std::to_string(strategy_id) + "." + std::to_string(ts_ns);
    auto check = [&](bool ok) {
        if (!ok)
            throw std::system_error(errno, std::system_category(), "记不了降级 " + name);
    };
    Fd d(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    check(d.fd >= 0);
    Fd f(::openat(d.fd, name.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
    check(f.fd >= 0);
    check(::fsync(f.fd) == 0 && ::fsync(d.fd) == 0); // 断电以后记录还在
}

std::int64_t last_demotion(const fs::path& root, std::uint32_t strategy_id) {
    std::error_code ec;
    fs::directory_iterator it(root / "demotions", ec), end;
    if (ec)
        reject("读不了降级记录目录：" + ec.message());
    std::int64_t last = 0;
    while (it != end) {
        std::string name = it->path().filename().string();
        auto dot = name.find('.');
        auto id = number(std::string_view(name).substr(0, dot));
        auto ts = dot == std::string::npos ? std::nullopt
                                           : number(std::string_view(name).substr(dot + 1));
        if (!id || !ts)
            reject("降级记录目录里有看不懂的文件 " + name);
        if (*id == strategy_id)
            last = std::max(last, *ts);
        it.increment(ec);
        if (ec)
            reject("读不了降级记录目录：" + ec.message());
    }
    return last;
}

} // namespace quant::approval

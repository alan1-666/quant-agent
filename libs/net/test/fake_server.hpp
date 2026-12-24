#pragma once

// 测试名只用英文：ctest 会把中文名重复编码一次，过滤器一条都匹配不上，空跑也算通过。
//
// 测试用：现场生成的证书、跑在同一个 io_context 上的本机假服务、按条件等待。
//
// 客户端和服务器在同一个线程上轮流跑，没有线程切换带来的不确定；不睡固定时间，
// 都是「跑事件循环直到条件成立」，超过 10 秒算失败。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include "quant/net/endpoint.hpp"
#include "stream.hpp"

namespace quant::net::test {

using namespace std::chrono_literals;
using asio::use_awaitable;

// 自签证书和私钥，PEM。现场生成，不进仓库。
struct Cert {
    std::string cert, key;

    explicit Cert(const std::string& dns_name) {
        std::unique_ptr<EVP_PKEY, void (*)(EVP_PKEY*)> pkey(EVP_EC_gen("P-256"), EVP_PKEY_free);
        std::unique_ptr<X509, void (*)(X509*)> x(X509_new(), X509_free);
        X509_set_version(x.get(), X509_VERSION_3);
        ASN1_INTEGER_set(X509_get_serialNumber(x.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(x.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(x.get()), 3600);
        X509_set_pubkey(x.get(), pkey.get());
        X509_NAME* name = X509_get_subject_name(x.get());
        // 名字不能都一样：OpenSSL 3.0 按名字找签发者，信任列表里有重名的就可能挑错
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(dns_name.c_str()), -1, -1,
                                   0);
        X509_set_issuer_name(x.get(), name);
        std::unique_ptr<X509_EXTENSION, void (*)(X509_EXTENSION*)> san(
            X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, dns_name.c_str()),
            X509_EXTENSION_free);
        X509_add_ext(x.get(), san.get(), -1);
        if (X509_sign(x.get(), pkey.get(), EVP_sha256()) == 0)
            throw std::runtime_error("生成测试证书失败");
        cert = pem([&](BIO* b) { return PEM_write_bio_X509(b, x.get()); });
        key = pem([&](BIO* b) {
            return PEM_write_bio_PrivateKey(b, pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
        });
    }

private:
    template <class F> static std::string pem(F write) {
        std::unique_ptr<BIO, int (*)(BIO*)> b(BIO_new(BIO_s_mem()), BIO_free);
        if (write(b.get()) != 1)
            throw std::runtime_error("导出测试证书失败");
        char* data = nullptr;
        const long n = BIO_get_mem_data(b.get(), &data);
        return {data, static_cast<std::size_t>(n)};
    }
};

inline const Cert& localhost_cert() {
    static const Cert c("DNS:localhost");
    return c;
}

// 假服务：每来一条连接就跑一遍 script，script 返回就断开。n 是第几条连接，从 1 开始。
class Server {
public:
    using Script = std::function<asio::awaitable<void>(Stream& s, int n)>;

    // cert 为空就是明文。port = 0 由系统挑一个空的。
    Server(asio::io_context& io, const Cert* cert, Script script, std::uint16_t port = 0)
        : state_(std::make_shared<State>(io, std::move(script), cert != nullptr)) {
        if (cert) {
            state_->ctx.use_certificate_chain(asio::buffer(cert->cert));
            state_->ctx.use_private_key(asio::buffer(cert->key), asio::ssl::context::pem);
        }
        auto& a = state_->acceptor;
        a.open(tcp::v4());
        a.set_option(tcp::acceptor::reuse_address(true));
        a.bind({asio::ip::address_v4::loopback(), port});
        a.listen();
        asio::co_spawn(io, accept(state_), rethrow);
    }
    ~Server() { close(); }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // 不再接新连接，已经连上的不管。
    void close() {
        error_code ignored;
        state_->acceptor.close(ignored);
    }
    Endpoint endpoint() const {
        return {.host = "localhost",
                .port = state_->acceptor.local_endpoint().port(),
                .tls = state_->tls};
    }
    int accepted() const { return state_->accepted; }

private:
    struct State {
        tcp::acceptor acceptor;
        asio::ssl::context ctx{asio::ssl::context::tls_server};
        Script script;
        bool tls;
        int accepted = 0;
        State(asio::io_context& io, Script s, bool t)
            : acceptor(io), script(std::move(s)), tls(t) {}
    };

    static void rethrow(std::exception_ptr e) {
        if (e)
            std::rethrow_exception(e);
    }
    static asio::awaitable<void> accept(std::shared_ptr<State> st) {
        for (;;) {
            error_code ec;
            auto& io = static_cast<asio::io_context&>(st->acceptor.get_executor().context());
            auto s = std::make_shared<Stream>(io, st->ctx, st->tls);
            co_await st->acceptor.async_accept(s->next_layer(),
                                               asio::redirect_error(use_awaitable, ec));
            if (ec)
                co_return;
            asio::co_spawn(io, serve(st, s, ++st->accepted), rethrow);
        }
    }
    static asio::awaitable<void> serve(std::shared_ptr<State> st, std::shared_ptr<Stream> s,
                                       int n) {
        try {
            co_await st->script(*s, n);
        } catch (const boost::system::system_error&) {
            // 客户端先断开了，对假服务来说是正常结束
        }
    }

    std::shared_ptr<State> state_;
};

// 服务器一侧的 TLS 握手。明文时什么都不做。
inline asio::awaitable<void> server_handshake(Stream& s, bool tls) {
    if (tls)
        co_await s.tls().async_handshake(asio::ssl::stream_base::server, use_awaitable);
}

class NetTest : public testing::Test {
protected:
    asio::io_context io;
    asio::ssl::context tls = [] {
        auto ctx = make_tls_context();
        ctx.add_certificate_authority(asio::buffer(localhost_cert().cert));
        return ctx;
    }();

    template <class Pred> [[nodiscard]] bool run_until(Pred pred) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!pred()) {
            io.restart();
            if (io.run_one_until(deadline) == 0)
                return pred();
        }
        return true;
    }
    // 跑到事件循环抛出一个异常为止，返回它的内容。正常跑不出异常就返回空串。
    [[nodiscard]] std::string run_until_throw() {
        try {
            (void)run_until([] { return false; });
        } catch (const std::runtime_error& e) {
            return e.what();
        }
        return "";
    }
    // 跑到没有任何未完成的操作为止。跑不完说明有东西没收干净。
    [[nodiscard]] bool drains() {
        io.restart();
        io.run_for(10s);
        return io.stopped();
    }
};

} // namespace quant::net::test

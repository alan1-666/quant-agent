#include "stream.hpp"

#include <stdexcept>

#include <boost/asio/connect.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

namespace quant::net {
namespace {

// 证书没过时，错误码只说「证书校验失败」。具体原因（过期、主机名不符、不受信任）在这里取。
std::string handshake_error(SSL* ssl, const error_code& ec) {
    std::string text = "TLS 握手失败：" + ec.message();
    if (const long verify = SSL_get_verify_result(ssl); verify != X509_V_OK)
        text += std::string("（") + X509_verify_cert_error_string(verify) + "）";
    return text;
}

} // namespace

asio::ssl::context make_tls_context() {
    asio::ssl::context ctx(asio::ssl::context::tls_client);
    if (SSL_CTX_set_min_proto_version(ctx.native_handle(), TLS1_2_VERSION) != 1)
        throw std::runtime_error("设置不了 TLS 的最低版本");
    ctx.set_default_verify_paths();
    ctx.set_verify_mode(asio::ssl::verify_peer);
    return ctx;
}

std::string host_header(const Endpoint& ep) {
    return ep.port == (ep.tls ? 443 : 80) ? ep.host : ep.host + ":" + std::to_string(ep.port);
}

asio::awaitable<std::string> open(Stream& s, const Endpoint& ep) {
    error_code ec;
    const auto token = asio::redirect_error(asio::use_awaitable, ec);

    tcp::resolver resolver(s.get_executor());
    const auto addrs = co_await resolver.async_resolve(ep.host, std::to_string(ep.port), token);
    if (ec)
        co_return "解析域名失败：" + ec.message();
    if (s.closed()) // 解析期间被关了。这时去连会把 socket 重新打开
        co_return "已关闭";

    co_await asio::async_connect(s.next_layer(), addrs, token);
    if (ec)
        co_return "连接失败：" + ec.message();
    if (s.closed())
        co_return "已关闭";
    // 请求都很小，不关掉 Nagle 的话可能要等上一个包的确认才发得出去
    s.next_layer().set_option(tcp::no_delay(true), ec);
    if (ec)
        co_return "设置 TCP_NODELAY 失败：" + ec.message();
    if (!ep.tls)
        co_return "";

    // 在连接上强制校验，不管传进来的上下文是怎么设的。
    // SSL_set1_host 认得出 IP，会改去核对证书里的 IP；SNI 按规定不能填 IP。
    SSL* ssl = s.tls().native_handle();
    s.tls().set_verify_mode(asio::ssl::verify_peer);
    error_code not_ip;
    asio::ip::make_address(ep.host, not_ip);
    if (SSL_set1_host(ssl, ep.host.c_str()) != 1 ||
        (not_ip && SSL_set_tlsext_host_name(ssl, ep.host.c_str()) != 1))
        co_return "设置不了要校验的主机名";
    co_await s.tls().async_handshake(asio::ssl::stream_base::client, token);
    if (ec)
        co_return handshake_error(ssl, ec);
    co_return "";
}

} // namespace quant::net

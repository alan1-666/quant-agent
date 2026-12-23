#pragma once

#include <cstdint>
#include <string>

#include <boost/asio/ssl/context.hpp>

namespace quant::net {

struct Endpoint {
    std::string host{}; // 域名或 IPv4 地址
    std::uint16_t port = 443;
    bool tls = true; // 关掉只给本机节点和测试用
};

// 客户端用的 TLS 上下文：最低 TLS 1.2，信任系统自带的根证书。可以给多个客户端共用。
// 证书链和主机名由客户端强制校验，在这个上下文上改校验方式
// （set_verify_mode、set_verify_callback）不起作用；
// 想多信任一张证书（测试里的自签证书）用它的 add_certificate_authority。
boost::asio::ssl::context make_tls_context();

} // namespace quant::net

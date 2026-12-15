#pragma once

#include "netherlink/common/error.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace nl::link {

// 端点 URI：
//   nl+tcp://192.168.1.10:47100          局域网直连（v1）
//   nl+tcp://[fe80::1]:47100             IPv6 字面量需要方括号
//   nl+relay://relay.example.com/<path>  远程中转（预留，未实现；端口缺省 443）
enum class EndpointScheme {
    tcp,
    relay,
};

struct Endpoint {
    EndpointScheme scheme = EndpointScheme::tcp;
    std::string    host;
    std::uint16_t  port = 0;
    std::string    path; // 仅 relay 使用，以 '/' 开头或为空

    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

[[nodiscard]] std::string_view schemeName(EndpointScheme scheme) noexcept;
[[nodiscard]] Result<Endpoint> parseEndpoint(std::string_view uri);
[[nodiscard]] std::string      toUri(const Endpoint& endpoint);

} // namespace nl::link

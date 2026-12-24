#pragma once

#include <string>
#include <string_view>

namespace nl::link {

// 配对时交换的 32 字符随机凭据只用作 MAC 密钥。重连和探测都不发送它。
std::string routeNonce();
std::string routeProof(std::string_view key, std::string_view role, std::string_view device,
                       std::string_view phoneNonce, std::string_view pcNonce);
bool isRouteAddress(std::string_view host);

} // namespace nl::link

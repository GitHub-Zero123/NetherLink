#include "netherlink/link/route_auth.hpp"
#include "netherlink/common/bytes.hpp"

#include <asio/ip/address_v4.hpp>
#include <blake2.h>
#include <random>
#include <stdexcept>

namespace nl::link {

std::string routeNonce() {
    std::random_device random;
    std::uniform_int_distribution<unsigned> byte(0, 255);
    Bytes nonce(16);
    for (auto& value : nonce) value = static_cast<std::uint8_t>(byte(random));
    return toHex(nonce);
}

std::string routeProof(std::string_view key, std::string_view role, std::string_view device,
                       std::string_view phoneNonce, std::string_view pcNonce) {
    std::string message = "NetherLink/routes/1";
    for (auto field : {role, device, phoneNonce, pcNonce}) {
        message += ":" + std::to_string(field.size()) + ":";
        message.append(field);
    }
    Bytes tag(32);
    if (key.size() != 32 || blake2s(tag.data(), tag.size(), message.data(), message.size(), key.data(), key.size())) {
        throw std::invalid_argument("Invalid route key");
    }
    return toHex(tag);
}

static unsigned ipv4(std::string_view host) {
    asio::error_code ec;
    auto ip = asio::ip::make_address_v4(std::string(host), ec);
    return ec ? 0U : ip.to_uint();
}

bool isRouteAddress(std::string_view host) {
    auto ip = ipv4(host);
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8 || (ip & 0xffc00000U) == 0x64400000U;
}

} // namespace nl::link

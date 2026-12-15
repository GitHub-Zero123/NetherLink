#include "netherlink/link/endpoint.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace nl::link {

namespace {

constexpr std::string_view kTcpPrefix   = "nl+tcp://";
constexpr std::string_view kRelayPrefix = "nl+relay://";
constexpr std::uint16_t    kRelayDefaultPort = 443;

Error invalid(const std::string_view uri, const std::string_view reason) {
    return makeError(
        ErrorCode::invalid_argument,
        "Invalid endpoint '" + std::string(uri) + "': " + std::string(reason),
        "Expected nl+tcp://<host>:<port> or nl+relay://<host>[:port]/<path>"
    );
}

bool isHostChar(const char character) {
    const auto value = static_cast<unsigned char>(character);
    return std::isalnum(value) != 0 || character == '.' || character == '-' || character == '_';
}

bool startsWithIgnoreCase(const std::string_view text, const std::string_view prefix) {
    return text.size() >= prefix.size()
        && std::equal(prefix.begin(), prefix.end(), text.begin(), [](const char left, const char right) {
               return std::tolower(static_cast<unsigned char>(left)) == std::tolower(static_cast<unsigned char>(right));
           });
}

} // namespace

std::string_view schemeName(const EndpointScheme scheme) noexcept {
    switch (scheme) {
        case EndpointScheme::tcp: return "nl+tcp";
        case EndpointScheme::relay: return "nl+relay";
    }
    return "unknown";
}

Result<Endpoint> parseEndpoint(const std::string_view uri) {
    Endpoint         endpoint;
    std::string_view rest;
    if (startsWithIgnoreCase(uri, kTcpPrefix)) {
        endpoint.scheme = EndpointScheme::tcp;
        rest            = uri.substr(kTcpPrefix.size());
    } else if (startsWithIgnoreCase(uri, kRelayPrefix)) {
        endpoint.scheme = EndpointScheme::relay;
        rest            = uri.substr(kRelayPrefix.size());
    } else {
        return invalid(uri, "unknown scheme");
    }

    // authority 与 path 分离；tcp 端点不允许 path。
    std::string_view authority = rest;
    if (const auto slash = rest.find('/'); slash != std::string_view::npos) {
        authority     = rest.substr(0, slash);
        endpoint.path = std::string(rest.substr(slash));
        if (endpoint.scheme == EndpointScheme::tcp && endpoint.path != "/") {
            return invalid(uri, "nl+tcp endpoints do not take a path");
        }
        if (endpoint.scheme == EndpointScheme::tcp) {
            endpoint.path.clear();
        }
    }

    std::string_view portText;
    if (!authority.empty() && authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) {
            return invalid(uri, "unterminated IPv6 literal");
        }
        endpoint.host = std::string(authority.substr(1, close - 1));
        const auto after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') {
                return invalid(uri, "unexpected characters after IPv6 literal");
            }
            portText = after.substr(1);
        }
        if (endpoint.host.empty()) {
            return invalid(uri, "empty IPv6 literal");
        }
    } else {
        const auto colon = authority.rfind(':');
        endpoint.host    = std::string(authority.substr(0, colon));
        if (colon != std::string_view::npos) {
            portText = authority.substr(colon + 1);
        }
        if (endpoint.host.empty() || !std::all_of(endpoint.host.begin(), endpoint.host.end(), isHostChar)) {
            return invalid(uri, "missing or malformed host");
        }
    }

    if (portText.empty()) {
        if (endpoint.scheme == EndpointScheme::tcp) {
            return invalid(uri, "nl+tcp endpoints require an explicit port");
        }
        endpoint.port = kRelayDefaultPort;
    } else {
        unsigned value = 0;
        const auto [end, error] = std::from_chars(portText.data(), portText.data() + portText.size(), value);
        if (error != std::errc{} || end != portText.data() + portText.size() || value == 0 || value > 65535) {
            return invalid(uri, "port must be 1..65535");
        }
        endpoint.port = static_cast<std::uint16_t>(value);
    }
    return endpoint;
}

std::string toUri(const Endpoint& endpoint) {
    std::string uri(schemeName(endpoint.scheme));
    uri += "://";
    const bool ipv6 = endpoint.host.find(':') != std::string::npos;
    uri += ipv6 ? "[" + endpoint.host + "]" : endpoint.host;
    uri += ":" + std::to_string(endpoint.port);
    uri += endpoint.path;
    return uri;
}

} // namespace nl::link

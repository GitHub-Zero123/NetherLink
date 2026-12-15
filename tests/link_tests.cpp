#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "test_support.hpp"

#include <asio/io_context.hpp>

#include <optional>

namespace {

using nl::ErrorCode;
using nl::link::EndpointScheme;
using nl::link::parseEndpoint;

void endpoints() {
    auto tcp = parseEndpoint("nl+tcp://192.168.1.10:47100");
    CHECK(tcp.ok());
    CHECK(tcp.value().scheme == EndpointScheme::tcp);
    CHECK(tcp.value().host == "192.168.1.10");
    CHECK(tcp.value().port == 47100);
    CHECK(nl::link::toUri(tcp.value()) == "nl+tcp://192.168.1.10:47100");

    auto ipv6 = parseEndpoint("nl+tcp://[fe80::1]:47100");
    CHECK(ipv6.ok());
    CHECK(ipv6.value().host == "fe80::1");
    CHECK(nl::link::toUri(ipv6.value()) == "nl+tcp://[fe80::1]:47100");

    auto relay = parseEndpoint("nl+relay://relay.example.com/v1/rooms/abc");
    CHECK(relay.ok());
    CHECK(relay.value().scheme == EndpointScheme::relay);
    CHECK(relay.value().port == 443);
    CHECK(relay.value().path == "/v1/rooms/abc");

    CHECK(parseEndpoint("NL+TCP://host:1").ok()); // scheme 不区分大小写

    CHECK(!parseEndpoint("tcp://host:1").ok());
    CHECK(!parseEndpoint("nl+tcp://host").ok());          // tcp 必须写端口
    CHECK(!parseEndpoint("nl+tcp://host:0").ok());
    CHECK(!parseEndpoint("nl+tcp://host:65536").ok());
    CHECK(!parseEndpoint("nl+tcp://host:12ab").ok());
    CHECK(!parseEndpoint("nl+tcp://:47100").ok());
    CHECK(!parseEndpoint("nl+tcp://host:1/path").ok());
    CHECK(!parseEndpoint("nl+tcp://[fe80::1:47100").ok());
    CHECK(!parseEndpoint("nl+tcp://bad host:1").ok());

    const auto invalid = parseEndpoint("nope");
    CHECK(invalid.error().code == ErrorCode::invalid_argument);
}

void reservedRelay() {
    asio::io_context io;
    auto             registry = nl::link::makeDefaultTransportRegistry(io);

    // 中转端点能找到占位实现，但任何操作都返回 transport_not_available
    const auto relayEndpoint = parseEndpoint("nl+relay://relay.example.com/room").value();
    auto       relay         = registry.find(relayEndpoint);
    CHECK(relay.ok());
    CHECK(relay.value()->name() == "relay");

    std::optional<ErrorCode> dialError;
    relay.value()->asyncDial(relayEndpoint, [&](nl::Result<std::unique_ptr<nl::link::IByteStream>> result) {
        if (!result.ok()) {
            dialError = result.error().code;
        }
    });
    CHECK(dialError == ErrorCode::transport_not_available);

    const auto listened = relay.value()->listen(relayEndpoint, [](auto) {});
    CHECK(!listened.ok());
    CHECK(listened.error().code == ErrorCode::transport_not_available);

    // TCP 由默认注册表提供
    const auto tcp = registry.find(parseEndpoint("nl+tcp://127.0.0.1:47100").value());
    CHECK(tcp.ok());
    CHECK(tcp.value()->name() == "tcp");

    // 没有任何传输时明确报错，不悄悄换用其他传输
    nl::link::TransportRegistry empty;
    const auto                  missing = empty.find(parseEndpoint("nl+tcp://127.0.0.1:47100").value());
    CHECK(!missing.ok());
    CHECK(missing.error().code == ErrorCode::transport_not_available);

    // 同名传输不能重复注册
    CHECK(!registry.add(nl::link::makeReservedRelayTransport()).ok());
    CHECK(!registry.add(nullptr).ok());
}

} // namespace

int main() {
    endpoints();
    reservedRelay();
    return nl::test::finish("link_tests");
}

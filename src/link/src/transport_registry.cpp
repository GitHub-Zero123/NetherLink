#include "netherlink/link/transport_registry.hpp"

#include "netherlink/link/tcp_transport.hpp"

#include <string>

namespace nl::link {

Result<void> TransportRegistry::add(std::unique_ptr<ITransport> transport) {
    if (!transport) {
        return makeError(ErrorCode::invalid_argument, "Cannot register a null transport");
    }
    for (const auto& existing : transports_) {
        if (existing->name() == transport->name()) {
            return makeError(
                ErrorCode::invalid_argument, "Transport '" + std::string(transport->name()) + "' is already registered"
            );
        }
    }
    transports_.push_back(std::move(transport));
    return {};
}

Result<ITransport*> TransportRegistry::find(const Endpoint& endpoint) const {
    for (const auto& transport : transports_) {
        if (transport->accepts(endpoint)) {
            return transport.get();
        }
    }
    return makeError(
        ErrorCode::transport_not_available,
        "No transport is available for " + std::string(schemeName(endpoint.scheme)) + " endpoints",
        "This build of NetherLink does not include that transport"
    );
}

TransportRegistry makeDefaultTransportRegistry(asio::io_context& io, TcpTransportOptions tcp) {
    TransportRegistry registry;
    (void)registry.add(makeTcpTransport(io, tcp));
    (void)registry.add(makeReservedRelayTransport());
    return registry;
}

} // namespace nl::link

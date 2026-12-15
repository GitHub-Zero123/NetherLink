#include "netherlink/link/transport_registry.hpp"

namespace nl::link {

namespace {

// 远程中转是预留入口：端点格式、注册位置、错误码都已固定，实现留给后续版本。
// 协议草案见 docs/relay-protocol.md。
class ReservedRelayTransport final : public ITransport {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "relay"; }

    [[nodiscard]] bool accepts(const Endpoint& endpoint) const noexcept override {
        return endpoint.scheme == EndpointScheme::relay;
    }

    void asyncDial(const Endpoint&, StreamHandler handler) override { handler(unavailable()); }

    [[nodiscard]] Result<Endpoint> listen(const Endpoint&, StreamHandler) override { return unavailable(); }

    void stopListening() noexcept override {}

private:
    static Error unavailable() {
        auto error = makeError(
            ErrorCode::transport_not_available,
            "Remote relay transport is reserved but not implemented in this version",
            "Connect the phone and the PC to the same LAN and use an nl+tcp:// endpoint"
        );
        error.retryable = false;
        return error;
    }
};

} // namespace

std::unique_ptr<ITransport> makeReservedRelayTransport() {
    return std::make_unique<ReservedRelayTransport>();
}

} // namespace nl::link

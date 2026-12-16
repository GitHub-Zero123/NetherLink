#pragma once

#include "netherlink/common/error.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/tcp_transport.hpp"
#include "netherlink/link/transport.hpp"

#include <asio/io_context.hpp>

#include <memory>
#include <vector>

namespace nl::link {

// 按端点选择传输实现。找不到时返回 transport_not_available，绝不悄悄换用其他传输。
class TransportRegistry {
public:
    // 同一端点类型只能注册一个实现；重复注册返回 invalid_argument。
    Result<void> add(std::unique_ptr<ITransport> transport);

    [[nodiscard]] Result<ITransport*> find(const Endpoint& endpoint) const;
    [[nodiscard]] std::size_t         size() const noexcept { return transports_.size(); }

private:
    std::vector<std::unique_ptr<ITransport>> transports_;
};

// 远程中转的占位实现：认领 nl+relay:// 端点，但所有操作都返回 transport_not_available。
// 正式实现落地时整体替换这个对象，上层代码不需要改动。
[[nodiscard]] std::unique_ptr<ITransport> makeReservedRelayTransport();

// 构造 v1 默认注册表：局域网 TCP（nl+tcp://）与中转占位（nl+relay://）。
[[nodiscard]] TransportRegistry makeDefaultTransportRegistry(asio::io_context& io, TcpTransportOptions tcp = {});

} // namespace nl::link

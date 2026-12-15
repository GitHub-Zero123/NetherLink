#pragma once

#include "netherlink/common/error.hpp"
#include "netherlink/link/endpoint.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace nl::link {

// L1 传输层：只负责建立"双向字节流"。上层（Noise、Mux、服务）不知道下面是局域网 TCP 还是中转。
// 所有回调都在驱动该传输的 io 线程上执行；实现不得自建线程。

struct TransportInfo {
    std::string               kind;            // "tcp" | "relay"
    bool                      relayed = false; // 上层据此调整截图质量、日志批量、超时
    std::chrono::milliseconds rttHint{0};      // 0 表示未知
    std::string               localAddress;
    std::string               remoteAddress;
};

using IoHandler = std::function<void(std::error_code, std::size_t)>;

class IByteStream {
public:
    virtual ~IByteStream() = default;

    // 读取至少 1 字节；buffer 在回调前必须保持有效。
    virtual void asyncReadSome(std::span<std::byte> buffer, IoHandler handler) = 0;
    // 写完整个 buffer 才回调；同一时刻只允许一个未完成的写。
    virtual void asyncWrite(std::span<const std::byte> buffer, IoHandler handler) = 0;
    virtual void close() noexcept = 0;

    [[nodiscard]] virtual TransportInfo info() const = 0;
};

using StreamHandler = std::function<void(Result<std::unique_ptr<IByteStream>>)>;

class ITransport {
public:
    virtual ~ITransport() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual bool             accepts(const Endpoint& endpoint) const noexcept = 0;

    // 设备侧使用；中转模式下 PC 也走这里（两端都向中转服务器拨号）。
    virtual void asyncDial(const Endpoint& endpoint, StreamHandler handler) = 0;

    // PC 局域网侧使用。每接受一个连接调用一次 handler，直到 stopListening。
    // endpoint.port 为 0 时由系统分配；返回实际监听的端点。
    [[nodiscard]] virtual Result<Endpoint> listen(const Endpoint& endpoint, StreamHandler handler) = 0;
    virtual void                       stopListening() noexcept = 0;
};

} // namespace nl::link

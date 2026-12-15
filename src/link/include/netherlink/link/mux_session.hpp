#pragma once

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/error.hpp"
#include "netherlink/link/transport.hpp"

#include <asio/io_context.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace nl::link {

// L3 多路复用会话：把一个已建立的字节流切成带通道号的帧（proto::MuxFrame），并维持心跳。
//
// 当前只开放 control 通道（0）：对端打开其他通道时以 CLOSE{not_implemented} 拒绝。
// logs / capture / bulk 通道及按通道的信用窗口在 M2 随对应服务加入，帧格式已经固定。
//
// 心跳：每 heartbeatInterval 发一次 PING（载荷为发送时刻，用于测 RTT）；
// 超过 idleTimeout 没有收到任何帧即判定断开（容忍 Wi-Fi 省电造成的延迟尖峰）。
//
// 线程：所有方法与回调都在驱动 io 的线程上执行。onClosed 恰好回调一次，之后不再有任何回调。
struct MuxSessionOptions {
    std::chrono::milliseconds heartbeatInterval{5'000};
    std::chrono::milliseconds idleTimeout{15'000};
    std::size_t               maxQueuedBytes = 32U * 1024U * 1024U; // 写队列上限，超过视为对端读不动
};

struct MuxSessionHandlers {
    std::function<void(std::uint32_t channel, Bytes payload)> onData;
    std::function<void(const Error& reason)>                   onClosed;
};

struct MuxSessionStats {
    std::uint64_t                            framesIn  = 0;
    std::uint64_t                            framesOut = 0;
    std::uint64_t                            bytesIn   = 0;
    std::uint64_t                            bytesOut  = 0;
    std::optional<std::chrono::milliseconds> rtt;
};

class MuxSession {
public:
    static std::shared_ptr<MuxSession> create(
        asio::io_context& io, std::unique_ptr<IByteStream> stream, MuxSessionOptions options = {}
    );
    virtual ~MuxSession() = default;

    virtual void start(MuxSessionHandlers handlers) = 0;

    // 在通道上发送一帧数据。会话已关闭、通道未打开或载荷过大时返回错误。
    virtual Result<void> send(std::uint32_t channel, std::span<const std::uint8_t> payload) = 0;
    Result<void>         sendText(std::uint32_t channel, std::string_view text) { return send(channel, asBytes(text)); }

    // 关闭底层连接；onClosed 以 reason 回调（异步，投递到 io）。重复调用无效果。
    virtual void close(Error reason) = 0;

    [[nodiscard]] virtual bool            closed() const noexcept = 0;
    [[nodiscard]] virtual TransportInfo   info() const            = 0;
    [[nodiscard]] virtual MuxSessionStats stats() const           = 0;
};

} // namespace nl::link

#pragma once

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/error.hpp"
#include "netherlink/link/transport.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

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
// control 通道（0）承载 JSON-RPC，一直开着。其他通道是按需打开的数据通道（例如 Mod 上传的 bulk 流）：
// - 打开：OPEN{meta JSON}，通道号由打开方分配（设备用奇数、PC 用偶数，见 firstChannelId），不需要等对方确认；
//   对方不接受时回 CLOSE{code, message}。
// - 流控：每个方向初始有 kDefaultChannelWindow 字节信用，发送消耗信用；接收方把数据交给处理函数之后
//   立即用 WINDOW 归还同样多的信用，所以处理得慢（例如写盘）时发送方自然停下来。
// - 关闭：双方各发一次 CLOSE（半关闭）。上传的约定：发送方发完数据后 CLOSE{}，接收方处理完再
//   CLOSE{结果 JSON}；两边都关闭后通道释放。会话断开时尚未关闭的通道以 {code, message} 回调 onClosed。
//
// 心跳：每 heartbeatInterval 发一次 PING（载荷为发送时刻，用于测 RTT）；
// 超过 idleTimeout 没有收到任何帧即判定断开（容忍 Wi-Fi 省电造成的延迟尖峰）。
//
// 线程：所有方法与回调都在驱动 io 的线程上执行。onClosed 恰好回调一次，之后不再有任何回调。
struct MuxSessionOptions {
    std::chrono::milliseconds heartbeatInterval{5'000};
    std::chrono::milliseconds idleTimeout{15'000};
    std::size_t               maxQueuedBytes = 32U * 1024U * 1024U; // 写队列上限，超过视为对端读不动
    std::uint32_t             firstChannelId = 1;                   // 本端打开的数据通道号：1,3,5…（设备）或 2,4,6…（PC）
};

// 一个数据通道的回调（都在 io 线程上）。
struct ChannelHandlers {
    std::function<void(Bytes payload)>               onData;     // 收到数据；返回后自动归还信用
    std::function<void()>                            onWritable; // 对方归还了信用，可以继续发送
    std::function<void(const nlohmann::json& info)>  onClosed;   // 对方关闭（info 为对方的 CLOSE 载荷），或会话断开 {code, message}
};

class MuxSession;
// 对方打开通道时询问本端：返回 nullopt 表示拒绝（回 CLOSE{not_implemented}）。
using ChannelAcceptor =
    std::function<std::optional<ChannelHandlers>(std::weak_ptr<MuxSession> mux, std::uint32_t channel, const nlohmann::json& meta)>;

struct MuxSessionHandlers {
    std::function<void(std::uint32_t channel, Bytes payload)> onData; // control 通道的数据
    std::function<void(const Error& reason)>                   onClosed;
    ChannelAcceptor                                            onOpen;
};

struct MuxSessionStats {
    std::uint64_t                            framesIn  = 0;
    std::uint64_t                            framesOut = 0;
    std::uint64_t                            bytesIn   = 0;
    std::uint64_t                            bytesOut  = 0;
    std::optional<std::chrono::milliseconds> rtt;
    std::size_t activeChannels = 0;
    std::size_t queuedBytes = 0;
    std::chrono::steady_clock::time_point lastActivity{}; // 不含心跳
};

class MuxSession {
public:
    static std::shared_ptr<MuxSession> create(
        asio::io_context& io, std::unique_ptr<IByteStream> stream, MuxSessionOptions options = {}
    );
    virtual ~MuxSession() = default;

    virtual void start(MuxSessionHandlers handlers) = 0;

    // 在通道上发送一帧数据。会话已关闭、通道未打开或载荷过大时返回错误；
    // 数据通道还要求 payload 不超过 credit(channel)。
    virtual Result<void> send(std::uint32_t channel, std::span<const std::uint8_t> payload) = 0;

    // 打开一个数据通道，返回通道号。
    virtual Result<std::uint32_t> openChannel(const nlohmann::json& meta, ChannelHandlers handlers) = 0;
    // 本端还能在这个通道上发送的字节数（通道不存在或本端已关闭时为 0）。
    [[nodiscard]] virtual std::size_t credit(std::uint32_t channel) const = 0;
    // 本端关闭这个通道（之后不能再发送）；info 作为 CLOSE 载荷发给对方。
    virtual void closeChannel(std::uint32_t channel, const nlohmann::json& info = nlohmann::json::object()) = 0;
    Result<void>         sendText(std::uint32_t channel, std::string_view text) { return send(channel, asBytes(text)); }

    // 关闭底层连接；onClosed 以 reason 回调（异步，投递到 io）。重复调用无效果。
    virtual void close(Error reason) = 0;

    [[nodiscard]] virtual bool            closed() const noexcept = 0;
    [[nodiscard]] virtual TransportInfo   info() const            = 0;
    [[nodiscard]] virtual MuxSessionStats stats() const           = 0;
};

} // namespace nl::link

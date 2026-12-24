#pragma once

#include "netherlink/link/mux_session.hpp"
#include "netherlink/link/rpc_peer.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>

namespace nl::link {

// 链路握手（PC 与 agent 共用的常量）。
//
// 首次配对发 link.hello；已配对路线先用 link.challenge 双向验证，hello 用 proof 代替 token。
//   params {protocol, token, device: {id, name}, agent_version}
//   result {protocol, pc: {id, name}, token?}
// 配对时：设备出示的是配对码或一次性令牌，PC 发放长期凭据，设备保存后用它重连。
// 失败时 PC 回复错误后关闭连接：令牌不符为 device_not_paired（设备不应自动重试），
// 协议版本不符为 protocol_error。握手完成之前，双方都不处理其他请求。
//
// 令牌是配对（M1 第 4 步：Noise XX + 公钥固定）落地之前的过渡认证；届时握手在 Noise 会话内进行，
// 令牌改为配对时的一次性令牌，消息格式不变。
inline constexpr int              kLinkProtocolVersion = 1;
inline constexpr std::string_view kHelloMethod         = "link.hello";

// 一条已建立的链路：mux 会话，其 control 通道承载 JSON-RPC。
// 收到无法解析的消息时关闭链路；链路关闭时 RpcPeer 以关闭原因结束全部未完成请求，然后回调 onClosed。
struct RpcLink {
    std::shared_ptr<MuxSession> mux;
    std::shared_ptr<RpcPeer>    rpc;

    void close(Error reason) const { mux->close(std::move(reason)); }
};

[[nodiscard]] RpcLink openRpcLink(
    asio::io_context& io, std::unique_ptr<IByteStream> stream, std::shared_ptr<const RpcMethodTable> methods,
    std::function<void(const Error& reason)> onClosed, MuxSessionOptions options = {}, ChannelAcceptor onOpen = {}
);

// 等长比较，避免令牌校验的时间侧信道。
[[nodiscard]] bool constantTimeEquals(std::string_view left, std::string_view right) noexcept;

} // namespace nl::link

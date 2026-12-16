#pragma once

#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/mux_session.hpp"
#include "netherlink/link/rpc_peer.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nl::agent {

// 本机回环地址：经 adb reverse 转发到 PC 的 USB 路线
[[nodiscard]] bool isLoopbackHost(std::string_view host) noexcept;

// 设备到 PC 的链路：设备主动拨号（手机不在局域网上开放端口），握手 link.hello 后把 methods 提供给 PC。
//
// 状态：connecting → handshaking → online；断开后进入 backoff，按指数退避（minBackoff..maxBackoff）重连。
// PC 拒绝令牌（device_not_paired）时进入 rejected 并停止重试，需要重新配对。
//
// 多个端点（例如 USB 与局域网）：每一轮按顺序依次拨号，第一个握手成功的就用它；整轮都不通才退避。
// 本机回环端点（127.0.0.1，经 adb reverse 转到 PC，即 USB 路线）放在最前面：线插着就走 USB，拔掉后自动回到局域网。
// 回环端点上的拒绝不算数（可能是另一台电脑的 adb reverse），只跳过它；其他端点的拒绝才进入 rejected。
// 经局域网在线时每隔 usbProbeInterval 试连一次回环端点：连得上（刚插上线、电脑开了 USB 路线）就断开重连，
// 改走 USB（中断约 1 秒）；改走失败（例如是别的电脑的 adb reverse）后 60 秒内不再试。
//
// 线程：所有方法在驱动 io 的线程上调用；registry 与 methods 的生命周期须覆盖本对象。
struct PcLinkOptions {
    std::vector<link::Endpoint> endpoints; // 按优先顺序，至少一个
    std::string               token;
    std::string               deviceId;
    std::string               deviceName;
    std::string               agentVersion;
    std::chrono::milliseconds minBackoff{1'000};
    // 上限 10 秒：daemon 重新拉起后，需要设备的命令最多等 15 秒让手机重新拨入（design.md §4.7）
    std::chrono::milliseconds maxBackoff{10'000};
    std::chrono::milliseconds helloTimeout{10'000};
    // 仅新配对设置总时限；首次成功后取消，已保存的连接始终自动重试。
    std::chrono::milliseconds pairingTimeout{0};
    std::chrono::milliseconds usbProbeInterval{5'000}; // 0 表示不试
    link::MuxSessionOptions   mux;
    link::ChannelAcceptor     acceptChannel; // PC 打开的数据通道（例如 Mod 上传）；为空时全部拒绝
    std::function<void()>     onOffline;     // 在线链路断开时立即撤销仍在执行的输入
};

class PcLink {
public:
    static std::shared_ptr<PcLink> create(
        asio::io_context& io, link::TransportRegistry& registry, PcLinkOptions options,
        std::shared_ptr<const link::RpcMethodTable> methods
    );
    virtual ~PcLink() = default;

    virtual void start() = 0;
    virtual void stop()  = 0;
    virtual void retryIfWaiting() = 0;

    // {state, endpoint, endpoints, route, attempts, last_error, pc, connected_ms, transport, rtt_ms}（不含任何令牌）
    // route：usb（回环端点）或 lan
    [[nodiscard]] virtual nlohmann::json status() const = 0;

    // 配对时 PC 发放的长期凭据：PcLink 已改用它重连；调用方取走后负责持久化（只返回一次）。
    virtual std::optional<std::string> takeIssuedToken() = 0;

    // 向 PC 发一条通知（例如游戏阶段变化 agent.state）。不在线时丢弃并返回 device_offline：
    // PC 在设备上线时会主动读取一次完整状态，不需要补发。
    virtual Result<void> notify(std::string method, nlohmann::json params) = 0;
};

} // namespace nl::agent

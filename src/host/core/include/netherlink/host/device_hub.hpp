#pragma once

#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/mux_session.hpp"
#include "netherlink/link/rpc_peer.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nl::host {

// PC 侧的设备接入点：监听局域网，等设备拨入；握手（link.hello）通过后按设备 ID 登记，
// 之后可以向设备发请求（game.exec 等）。nlk daemon 持有它（M1 第 3 步）。
//
// - 同一设备 ID 的新连接替换旧连接，旧连接上未完成的请求以 device_offline 失败；
// - 握手超时、令牌不符、协议版本不符的连接被关闭，计入 rejected_connections；
// - 线程：所有方法与回调都在驱动 io 的线程上执行；registry 的生命周期须覆盖本对象。
struct DeviceHubOptions {
    link::Endpoint            listen;   // 例如 nl+tcp://0.0.0.0:47100；端口 0 由系统分配
    std::string               token;    // 可选：固定令牌（开发用的过渡认证，见 netherlink/link/rpc_link.hpp）
    std::vector<std::string>  trustedTokens; // 已配对设备的长期凭据（由调用方持久化）
    std::map<std::string, std::string> pairedKeys;
    std::function<std::vector<std::string>()> routeHosts;
    std::string               pcId;
    std::string               pcName;
    std::chrono::milliseconds helloTimeout{10'000};
    link::MuxSessionOptions   mux;
};

// 一次配对窗口：手机输入 6 位配对码，或扫描二维码得到一次性令牌，二者择一。
// 成功后为该设备发放长期凭据（在 link.hello 的结果中返回），窗口随即关闭；
// 超时或错误次数达到 maxAttempts 也会关闭。窗口外配对码无效。
struct PairingOffer {
    std::string          code;         // 6 位数字
    std::string          oneTimeToken; // 二维码中的 ot，可为空
    std::chrono::seconds duration{300};
    int                  maxAttempts = 5;
};

class DeviceHub {
public:
    static std::shared_ptr<DeviceHub> create(
        asio::io_context& io, link::TransportRegistry& registry, DeviceHubOptions options
    );
    virtual ~DeviceHub() = default;

    // 开始监听，返回实际端点。
    virtual Result<link::Endpoint> start() = 0;
    virtual void                   stop()  = 0;

    // device 为设备 ID 或名称；为空时要求恰好一台设备在线。
    // 没有设备在线返回 device_offline；有多台且未指定返回 invalid_argument。
    virtual void request(
        std::string_view device, std::string method, nlohmann::json params, std::chrono::milliseconds timeout,
        link::RpcReply reply
    ) = 0;

    // 已握手设备的 mux 会话，用来打开数据通道（例如 Mod 上传）。device 的含义同 request。
    [[nodiscard]] virtual Result<std::shared_ptr<link::MuxSession>> mux(std::string_view device) const = 0;

    // 设备上线（握手完成）时回调，参数同 devices() 中的一项。
    virtual void setOnDeviceOnline(std::function<void(const nlohmann::json& device)> handler) = 0;
    // 设备下线（它的当前连接关闭；被同一设备的新连接替换时不回调）。
    virtual void setOnDeviceOffline(std::function<void(const std::string& deviceId)> handler) = 0;
    // 已握手的设备发来的通知（例如 agent.state）。
    virtual void setOnDeviceNotification(
        std::function<void(const std::string& deviceId, const std::string& method, const nlohmann::json& params)> handler
    ) = 0;

    // 配对窗口。同一时刻只有一个；再次打开会替换旧窗口。
    virtual Result<void> openPairing(PairingOffer offer) = 0;
    virtual void         closePairing()                  = 0;
    // 配对成功：设备信息与新发放的长期凭据（调用方负责持久化，下次启动按设备 ID 放进 pairedKeys）。
    virtual void setOnPaired(std::function<void(const nlohmann::json& device, const std::string& token)> handler) = 0;
    // 配对窗口结束：paired | expired | too_many_attempts | cancelled
    virtual void setOnPairingClosed(std::function<void(const std::string& reason)> handler) = 0;

    // [{id, name, agent_version, remote, route, connected_ms, rtt_ms}]；route：usb（adb reverse）| tcp | null（旧版 agent）
    [[nodiscard]] virtual nlohmann::json devices() const = 0;
    // {listening, endpoint, devices, accepted_connections, rejected_connections, pairing}
    [[nodiscard]] virtual nlohmann::json status() const = 0;
};

} // namespace nl::host

#pragma once

#include "netherlink/common/error.hpp"
#include "netherlink/link/endpoint.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace nl::host {

// nlk daemon（design.md §4.7）：PC 侧长连接的持有者。
//
// - 持有 DeviceHub（手机拨入的长连接）与每台设备的状态（在线、游戏阶段、world_epoch、就绪条件），
//   状态由手机推送的 agent.state 维护，所以 status / wait 不需要往手机跑来回；
// - 经本机控制通道（control.hpp）为 nlk 提供方法：daemon.status / daemon.stop / devices /
//   device.state / device.call / device.wait / logs.wait / pair.open / pair.cancel；
// - 已配对设备的长期凭据保存在 <home>/trusted.json；daemon 的端口与令牌写在 <home>/daemon.json；
// - 有已配对设备时不因空闲退出；没有已配对设备、也没有设备在线、且 idleExit 内没有调用时退出。
struct DaemonOptions {
    std::filesystem::path     home;            // 状态目录，例如 %LOCALAPPDATA%\NetherLink
    link::Endpoint            listen;          // 设备拨入的端点，默认 nl+tcp://0.0.0.0:47100
    std::uint16_t             controlPort = 0; // 0 由系统分配
    std::string               version;
    std::chrono::milliseconds idleExit{30 * 60 * 1000};

    // 配对窗口（给人看的部分）由调用方提供，例如 Windows 上的桌面窗口；没有桌面时留空。
    // opened：{code, uri, address, addresses, pc_name, expires_in_s}；updated：paired | expired | cancelled | too_many_attempts
    std::function<void(const nlohmann::json& pairing)>                               onPairingOpened;
    std::function<void(const std::string& state, const std::string& deviceName)>    onPairingUpdated;
};

struct DaemonInfo {
    int           pid  = 0;
    std::uint16_t port = 0;
    std::string   token;
    std::string   version;
    bool          activity = false;
};

class Daemon {
public:
    static std::unique_ptr<Daemon> create(DaemonOptions options);
    virtual ~Daemon() = default;

    // 开始监听设备与 nlk，写出 daemon.json。
    virtual Result<void> start() = 0;
    // 在调用线程上运行，直到 stop。
    virtual void run() = 0;
    // 线程安全。
    virtual void stopAsync()     = 0;
    virtual void cancelPairing() = 0;

    [[nodiscard]] virtual DaemonInfo info() const = 0;
};

// 状态目录：优先 NLK_HOME；Windows 用 %LOCALAPPDATA%\NetherLink，
// macOS 用 ~/Library/Application Support/NetherLink，其余平台用 ~/.local/share/netherlink。
[[nodiscard]] std::filesystem::path defaultHome(const std::function<std::optional<std::string>(std::string_view)>& env);

[[nodiscard]] std::optional<DaemonInfo> readDaemonInfo(const std::filesystem::path& home);

} // namespace nl::host

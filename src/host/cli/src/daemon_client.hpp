#pragma once

#include "netherlink/cli/spec.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"

#include <chrono>
#include <filesystem>
#include <string>

namespace nl::cli {

struct DaemonConnection {
    std::filesystem::path home;
    host::DaemonInfo      info;
    bool                  ephemeral = false; // 宿主作业禁止脱离且会在命令结束时杀死子进程
};

// nlk 的数据目录（NLK_HOME 或平台默认目录）：daemon 信息、凭据、同步缓存。
[[nodiscard]] std::filesystem::path homeFor(const Context& context);

// 找到正在运行的 daemon；不在、或版本与本 nlk 不一致时（autostart）在后台拉起新的。
[[nodiscard]] Result<DaemonConnection> ensureDaemon(const Context& context, bool autostart = true);

// 一次控制调用；timeout 是整个调用的上限（等待类方法要比它们的 timeout_ms 多留一点余量）。
[[nodiscard]] host::ControlResponse callDaemon(
    const DaemonConnection& daemon, const std::string& method, const nlohmann::json& params,
    std::chrono::milliseconds timeout
);

// 若当前连接指向无法脱离宿主作业的临时 daemon，发送 daemon.stop 并等待其优雅退出。
void stopEphemeralDaemon(const DaemonConnection& daemon);

// `nlk daemon run`：在当前进程中运行 daemon，直到被停止。返回进程退出码。
int runDaemonForeground(const Context& context, std::ostream& out, std::ostream& err);

} // namespace nl::cli

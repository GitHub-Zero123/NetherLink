#pragma once

#include "netherlink/common/error.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace nl::agent {

// 游戏内运行时（_netherlink，见 android/.../nl_runtime.py）的接入点。
//
// - 只在本机回环监听；端口由系统分配，随启动参数交给游戏进程；
// - 每次启动游戏前 openSession() 生成新的会话令牌，运行时的首条消息 runtime.hello 必须携带它；
// - 同一时刻只保留一个已认证的运行时连接，新的认证连接会替换旧连接；
// - 请求以 JSON-RPC 发给运行时，响应按 ID 关联；超时与断线都会以明确的错误回调，绝不静默丢弃。
//
// 线程：所有公开方法与回调都在驱动 io_context 的线程上执行（调用方负责 post）。
struct RuntimeHubOptions {
    std::string               bindAddress = "127.0.0.1";
    std::uint16_t             port        = 0; // 0 = 系统分配
    std::chrono::milliseconds helloTimeout{10'000};
};

using RuntimeResponse = std::function<void(Result<nlohmann::json>)>;

class RuntimeHub {
public:
    static std::shared_ptr<RuntimeHub> create(asio::io_context& io, RuntimeHubOptions options = {});
    virtual ~RuntimeHub() = default;

    // 绑定并开始接受连接，返回实际端口。
    virtual Result<std::uint16_t> start() = 0;
    virtual void                  stop() = 0;

    // 生成新的会话令牌（32 位十六进制）。已有连接被关闭，其未完成请求以 game_not_running 失败。
    virtual std::string openSession() = 0;

    // 发送请求。成功时回调 result；运行时返回 JSON-RPC 错误、未连接、超时、断线时回调 Error。
    // 超时的含义是"没有在时限内拿到结果"，运行时那边的代码可能仍在执行。
    virtual void request(std::string method, nlohmann::json params, std::chrono::milliseconds timeout,
                         RuntimeResponse callback) = 0;

    // 已认证的运行时发来的通知（runtime.hello 除外），例如 runtime.world {in_world, level_id}。
    virtual void setNotificationHandler(std::function<void(const std::string& method, const nlohmann::json& params)> handler) = 0;

    // {listening_port, session_open, connected, hello, pending, completed, ...}
    [[nodiscard]] virtual nlohmann::json status() const = 0;
};

} // namespace nl::agent

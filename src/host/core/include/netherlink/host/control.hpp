#pragma once

#include "netherlink/common/error.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace nl::host {

// nlk 与 daemon 之间的本机控制通道（design.md §4.7）。
//
// - 承载：127.0.0.1 上的 TCP，每次 nlk 调用一个短连接，一问一答。端口与令牌写在 daemon.json 里
//   （用户私有目录），请求必须带上令牌；不接受其他地址的连接。
// - 帧：u32 BE 长度 + UTF-8 JSON（与设备链路 control 层的帧格式相同）。
//   请求 {"token","method","params"}；
//   回复 {"ok":true,"result":...} 或 {"ok":false,"error":{code,message,hint,then,user_steps,retryable},"data":...}。
// - 回复可以是异步的（例如 wait 等到状态变化）：处理器保存 respond，稍后调用一次。
struct ControlFailure {
    Error          error;
    std::string    then;                   // 接着执行的命令，例如 "nlk wait world --session s-1"
    std::vector<std::string> userSteps;    // 需要用户做的事（needs_user_action）
    nlohmann::json data = nullptr;         // 失败时仍有意义的数据（例如超时时的当前状态）
};

struct ControlResponse {
    bool           ok = false;
    nlohmann::json result = nullptr;
    ControlFailure failure;
};

using ControlRespond = std::function<void(ControlResponse)>;
using ControlHandler = std::function<void(const std::string& method, const nlohmann::json& params, ControlRespond respond)>;

[[nodiscard]] ControlResponse controlOk(nlohmann::json result);
[[nodiscard]] ControlResponse controlFail(Error error, nlohmann::json data = nullptr, std::string then = {},
                                          std::vector<std::string> userSteps = {});

[[nodiscard]] nlohmann::json   controlResponseToJson(const ControlResponse& response);
[[nodiscard]] ControlResponse  controlResponseFromJson(const nlohmann::json& value);

class ControlServer {
public:
    // 在 io 上监听 127.0.0.1:port（0 由系统分配）。handler 在 io 线程上调用。
    static Result<std::shared_ptr<ControlServer>> start(
        asio::io_context& io, std::uint16_t port, std::string token, ControlHandler handler
    );
    virtual ~ControlServer() = default;
    [[nodiscard]] virtual std::uint16_t port() const = 0;
    virtual void                        stop()       = 0;
};

// 阻塞调用（nlk 使用）：连接、发送请求、等回复或超时。连接失败返回 daemon_unavailable。
[[nodiscard]] ControlResponse controlCall(
    std::uint16_t port, const std::string& token, const std::string& method, const nlohmann::json& params,
    std::chrono::milliseconds timeout, std::stop_token stop = {}
);

} // namespace nl::host

#pragma once

#include "netherlink/common/error.hpp"
#include "netherlink/proto/jsonrpc.hpp"

#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace nl::link {

// L4 control：对称的 JSON-RPC 2.0 端点。两端都可以发起请求，也都可以注册方法。
// 不关心下面是 mux 的 control 通道还是别的承载，只需要一个"发送一条消息"的函数。
//
// - 每个请求要么拿到结果，要么拿到明确的 Error（对端错误、超时、shutdown），回调恰好一次；
// - 方法处理器可以异步回复：保存 reply 稍后调用即可；peer 关闭后再调用 reply 无效果；
// - 线程：所有方法与回调都在驱动 io 的线程上执行。

using RpcReply       = std::function<void(Result<nlohmann::json>)>;
using RpcMethod      = std::function<void(const nlohmann::json& params, RpcReply reply)>;
using RpcMethodTable = std::map<std::string, RpcMethod, std::less<>>;
using RpcNotifyHandler = std::function<void(const proto::RpcNotification&)>;

class RpcPeer {
public:
    using Sender = std::function<Result<void>(std::string_view text)>;

    static std::shared_ptr<RpcPeer> create(
        asio::io_context& io, Sender sender, std::shared_ptr<const RpcMethodTable> methods
    );
    virtual ~RpcPeer() = default;

    // 处理收到的一条消息。返回错误表示对端违反协议，调用方应关闭连接。
    virtual Result<void> receive(std::string_view text) = 0;

    virtual void         call(std::string method, nlohmann::json params, std::chrono::milliseconds timeout,
                              RpcReply reply)                                        = 0;
    virtual Result<void> notify(std::string method, nlohmann::json params)          = 0;
    virtual void         setNotificationHandler(RpcNotifyHandler handler)            = 0;

    // 以 reason 结束所有未完成的请求；之后的 call 立即以 reason 失败，收到的消息被忽略。
    virtual void shutdown(const Error& reason) = 0;

    // 等待对端响应的请求和本端尚未回复的请求总数。
    [[nodiscard]] virtual std::size_t pending() const noexcept = 0;
};

} // namespace nl::link

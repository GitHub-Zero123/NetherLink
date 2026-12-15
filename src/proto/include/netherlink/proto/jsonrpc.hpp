#pragma once

#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace nl::proto {

// JSON-RPC 2.0 envelope。约束：
// - id 为非空字符串或有符号 64 位整数，不允许 null 或浮点；
// - params 缺省按空 object 处理；
// - 响应必须且只能包含 result 或 error 之一；
// - 不支持 batch。
using RpcId = std::variant<std::int64_t, std::string>;

struct RpcRequest {
    RpcId          id;
    std::string    method;
    nlohmann::json params = nlohmann::json::object();
};

struct RpcNotification {
    std::string    method;
    nlohmann::json params = nlohmann::json::object();
};

struct RpcErrorObject {
    int            code = 0;
    std::string    message;
    nlohmann::json data; // NetherLink 约定 data.code 为 nl::ErrorCode 的字符串形式
};

struct RpcResponse {
    RpcId                          id;
    std::optional<nlohmann::json>  result;
    std::optional<RpcErrorObject>  error;
};

using RpcMessage = std::variant<RpcRequest, RpcNotification, RpcResponse>;

// 标准 JSON-RPC 错误码与 NetherLink 业务错误码（-32000 段）。
namespace rpc_code {
inline constexpr int parse_error      = -32700;
inline constexpr int invalid_request  = -32600;
inline constexpr int method_not_found = -32601;
inline constexpr int invalid_params   = -32602;
inline constexpr int internal_error   = -32603;
inline constexpr int application      = -32000;
} // namespace rpc_code

[[nodiscard]] Result<RpcMessage> parseRpcMessage(std::string_view text);

[[nodiscard]] nlohmann::json toJson(const RpcMessage& message);
[[nodiscard]] std::string    serialize(const RpcMessage& message);

[[nodiscard]] nlohmann::json idToJson(const RpcId& id);

// nl::Error 与 JSON-RPC error 对象互转，error.data.code 携带稳定错误码。
[[nodiscard]] RpcErrorObject toRpcError(const Error& error);
[[nodiscard]] Error          fromRpcError(const RpcErrorObject& error);

} // namespace nl::proto

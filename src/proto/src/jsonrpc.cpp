#include "netherlink/proto/jsonrpc.hpp"

#include <limits>

namespace nl::proto {

namespace {

using json = nlohmann::json;

Error invalid(std::string message) {
    return makeError(ErrorCode::protocol_error, std::move(message));
}

Result<RpcId> parseId(const json& value) {
    if (value.is_string()) {
        auto text = value.get<std::string>();
        if (text.empty()) {
            return invalid("JSON-RPC id must not be an empty string");
        }
        return RpcId{std::move(text)};
    }
    if (value.is_number_unsigned()) {
        const auto number = value.get<std::uint64_t>();
        if (number > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return invalid("JSON-RPC id exceeds the signed 64-bit range");
        }
        return RpcId{static_cast<std::int64_t>(number)};
    }
    if (value.is_number_integer()) {
        return RpcId{value.get<std::int64_t>()};
    }
    return invalid("JSON-RPC id must be a non-empty string or an integer");
}

json paramsOrEmpty(const json& object) {
    const auto found = object.find("params");
    if (found == object.end()) {
        return json::object();
    }
    return *found;
}

} // namespace

json idToJson(const RpcId& id) {
    return std::visit([](const auto& value) { return json(value); }, id);
}

Result<RpcMessage> parseRpcMessage(const std::string_view text) {
    json document = json::parse(text.begin(), text.end(), nullptr, false);
    if (document.is_discarded()) {
        return invalid("Frame payload is not valid JSON");
    }
    if (!document.is_object()) {
        return invalid("JSON-RPC message must be an object (batches are not supported)");
    }
    const auto version = document.find("jsonrpc");
    if (version == document.end() || !version->is_string() || version->get<std::string>() != "2.0") {
        return invalid("JSON-RPC message must declare jsonrpc \"2.0\"");
    }

    const auto method = document.find("method");
    const auto id     = document.find("id");

    if (method != document.end()) {
        if (!method->is_string() || method->get<std::string>().empty()) {
            return invalid("JSON-RPC method must be a non-empty string");
        }
        if (document.contains("result") || document.contains("error")) {
            return invalid("JSON-RPC request must not carry result or error");
        }
        if (id == document.end()) {
            return RpcMessage{RpcNotification{method->get<std::string>(), paramsOrEmpty(document)}};
        }
        auto parsedId = parseId(*id);
        if (!parsedId) {
            return std::move(parsedId).error();
        }
        return RpcMessage{RpcRequest{std::move(parsedId).value(), method->get<std::string>(), paramsOrEmpty(document)}};
    }

    if (id == document.end()) {
        return invalid("JSON-RPC message has neither method nor id");
    }
    auto parsedId = parseId(*id);
    if (!parsedId) {
        return std::move(parsedId).error();
    }
    const auto result = document.find("result");
    const auto error  = document.find("error");
    if ((result == document.end()) == (error == document.end())) {
        return invalid("JSON-RPC response must contain exactly one of result or error");
    }

    RpcResponse response;
    response.id = std::move(parsedId).value();
    if (result != document.end()) {
        response.result = *result;
        return RpcMessage{std::move(response)};
    }
    if (!error->is_object()) {
        return invalid("JSON-RPC error must be an object");
    }
    const auto code    = error->find("code");
    const auto message = error->find("message");
    if (code == error->end() || !code->is_number_integer() || message == error->end() || !message->is_string()) {
        return invalid("JSON-RPC error must contain an integer code and a string message");
    }
    RpcErrorObject object;
    object.code    = code->get<int>();
    object.message = message->get<std::string>();
    if (const auto data = error->find("data"); data != error->end()) {
        object.data = *data;
    }
    response.error = std::move(object);
    return RpcMessage{std::move(response)};
}

json toJson(const RpcMessage& message) {
    json out{{"jsonrpc", "2.0"}};
    std::visit(
        [&out](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, RpcRequest>) {
                out["id"]     = idToJson(value.id);
                out["method"] = value.method;
                out["params"] = value.params;
            } else if constexpr (std::is_same_v<T, RpcNotification>) {
                out["method"] = value.method;
                out["params"] = value.params;
            } else {
                out["id"] = idToJson(value.id);
                if (value.error) {
                    json error{{"code", value.error->code}, {"message", value.error->message}};
                    if (!value.error->data.is_null()) {
                        error["data"] = value.error->data;
                    }
                    out["error"] = std::move(error);
                } else {
                    out["result"] = value.result.value_or(json(nullptr));
                }
            }
        },
        message
    );
    return out;
}

std::string serialize(const RpcMessage& message) {
    // 非法 UTF-8 用替换字符输出，保证帧始终是合法 UTF-8 JSON。
    return toJson(message).dump(-1, ' ', false, json::error_handler_t::replace);
}

RpcErrorObject toRpcError(const Error& error) {
    RpcErrorObject object;
    switch (error.code) {
        case ErrorCode::invalid_argument: object.code = rpc_code::invalid_params; break;
        case ErrorCode::not_implemented: object.code = rpc_code::method_not_found; break;
        case ErrorCode::internal_error: object.code = rpc_code::internal_error; break;
        default: object.code = rpc_code::application; break;
    }
    object.message = error.message;
    object.data    = json{
        {"code", std::string(toString(error.code))},
        {"retryable", error.retryable},
        {"needs_user_action", error.needsUserAction},
    };
    if (!error.hint.empty()) {
        object.data["hint"] = error.hint;
    }
    return object;
}

Error fromRpcError(const RpcErrorObject& object) {
    Error error;
    error.message = object.message;
    error.code    = ErrorCode::internal_error;
    if (object.data.is_object()) {
        if (const auto code = object.data.find("code"); code != object.data.end() && code->is_string()) {
            error.code = errorCodeFromString(code->get<std::string>()).value_or(ErrorCode::internal_error);
        }
        error.hint            = object.data.value("hint", std::string{});
        error.retryable       = object.data.value("retryable", false);
        error.needsUserAction = object.data.value("needs_user_action", false);
    } else if (object.code == rpc_code::method_not_found) {
        error.code = ErrorCode::not_implemented;
    } else if (object.code == rpc_code::invalid_params) {
        error.code = ErrorCode::invalid_argument;
    }
    return error;
}

} // namespace nl::proto

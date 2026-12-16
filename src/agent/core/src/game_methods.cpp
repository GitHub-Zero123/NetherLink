#include "netherlink/agent/game_methods.hpp"

#include <chrono>
#include <string>
#include <utility>

namespace nl::agent {

namespace {

using json = nlohmann::json;

constexpr std::int64_t kDefaultExecTimeoutMs = 30'000;
constexpr std::int64_t kDefaultPingTimeoutMs = 5'000;
constexpr std::int64_t kMaxTimeoutMs         = 24LL * 3600 * 1000;

Result<std::chrono::milliseconds> timeoutParam(const json& params, const std::int64_t fallback) {
    const auto found = params.find("timeout_ms");
    if (found == params.end() || found->is_null()) {
        return std::chrono::milliseconds(fallback);
    }
    if (!found->is_number_integer() || found->get<std::int64_t>() <= 0 || found->get<std::int64_t>() > kMaxTimeoutMs) {
        return makeError(ErrorCode::invalid_argument, "timeout_ms must be a positive integer (milliseconds)");
    }
    return std::chrono::milliseconds(found->get<std::int64_t>());
}

} // namespace

void addGameMethods(link::RpcMethodTable& table, std::shared_ptr<RuntimeHub> hub, std::function<json()> agentStatus) {
    table["agent.status"] = [agentStatus = std::move(agentStatus)](const json&, const link::RpcReply& reply) {
        reply(agentStatus ? agentStatus() : json::object());
    };

    table["game.exec"] = [hub](const json& params, const link::RpcReply& reply) {
        const auto side = params.find("side");
        if (side == params.end() || !side->is_string() || (*side != "client" && *side != "server")) {
            reply(makeError(ErrorCode::invalid_argument, "side must be \"client\" or \"server\""));
            return;
        }
        const auto code = params.find("code");
        if (code == params.end() || !code->is_string()) {
            reply(makeError(ErrorCode::invalid_argument, "code must be a string"));
            return;
        }
        auto timeout = timeoutParam(params, kDefaultExecTimeoutMs);
        if (!timeout) {
            reply(std::move(timeout).error());
            return;
        }
        hub->request("py.exec", json{{"side", *side}, {"code", *code}}, timeout.value(), reply);
    };

    table["game.automation"] = [hub](const json& params, const link::RpcReply& reply) {
        auto timeout = timeoutParam(params, 10'000);
        if (!params.is_object() || !params.contains("op") || !params["op"].is_string() ||
            !timeout || timeout.value().count() > 60'000 || params.dump().size() > 65536) {
            reply(makeError(ErrorCode::invalid_argument, "Expected an automation op, <=64 KiB and timeout_ms in 1..60000"));
            return;
        }
        auto request = params;
        request["timeout_ms"] = timeout.value().count();
        // 让游戏先释放输入、返回失败步骤，RPC 层的超时只负责兜底。
        hub->request("game.automation", std::move(request), timeout.value() + std::chrono::seconds(2), reply);
    };

    // 重载：python 热更已加载的模块（给出 modules 时只更新这些）；addons / world 重开存档（addons 先重载资源）。
    // 存档重开后重新进入世界由运行时的 runtime.world 通知体现（world_epoch 加一），调用方据此等待。
    table["game.reload"] = [hub](const json& params, const link::RpcReply& reply) {
        const auto kind = params.value("kind", "");
        if (kind != "python" && kind != "addons" && kind != "world") {
            reply(makeError(ErrorCode::invalid_argument, "kind must be python, addons or world"));
            return;
        }
        auto timeout = timeoutParam(params, 30'000);
        if (!timeout) {
            reply(std::move(timeout).error());
            return;
        }
        if (kind == "python") {
            json modules = params.value("modules", json::array());
            if (!modules.is_array()) {
                reply(makeError(ErrorCode::invalid_argument, "modules must be an array of module names"));
                return;
            }
            hub->request("py.reload", json{{"modules", std::move(modules)}}, timeout.value(), reply);
            return;
        }
        hub->request("world.reload", json{{"addons", kind == "addons"}}, timeout.value(), reply);
    };

    table["game.ping"] = [hub](const json& params, const link::RpcReply& reply) {
        auto timeout = timeoutParam(params, kDefaultPingTimeoutMs);
        if (!timeout) {
            reply(std::move(timeout).error());
            return;
        }
        hub->request("runtime.ping", json::object(), timeout.value(), reply);
    };
}

} // namespace nl::agent

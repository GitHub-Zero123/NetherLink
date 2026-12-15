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

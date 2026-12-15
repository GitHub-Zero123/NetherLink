#include "netherlink/cli/app.hpp"
#include "exit_codes.hpp"

namespace nl::cli {

int exitCodeFor(const ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::invalid_argument: return exit_code::usage;
        case ErrorCode::transport_not_available:
        case ErrorCode::daemon_unavailable:
        case ErrorCode::device_not_paired:
        case ErrorCode::device_offline: return exit_code::link_unavailable;
        case ErrorCode::game_not_running:
        case ErrorCode::game_world_not_ready: return exit_code::game_state;
        case ErrorCode::timeout: return exit_code::timeout;
        case ErrorCode::python_exception: return exit_code::python_exception;
        case ErrorCode::needs_user_action: return exit_code::needs_user_action;
        default: return exit_code::failure;
    }
}

nlohmann::json exitCodeTable() {
    return nlohmann::json::array({
        {{"code", exit_code::success}, {"meaning", "success"}},
        {{"code", exit_code::failure}, {"meaning", "other failure; see error.code"}},
        {{"code", exit_code::usage}, {"meaning", "usage error"}},
        {{"code", exit_code::link_unavailable}, {"meaning", "device offline, not paired, or link unavailable"}},
        {{"code", exit_code::game_state}, {"meaning", "game not running or not in the required state"}},
        {{"code", exit_code::timeout}, {"meaning", "timed out (including --until without a match)"}},
        {{"code", exit_code::python_exception}, {"meaning", "executed Python raised; result is still in data"}},
        {{"code", exit_code::needs_user_action}, {"meaning", "needs user action; stop retrying and ask the user"}},
    });
}

} // namespace nl::cli

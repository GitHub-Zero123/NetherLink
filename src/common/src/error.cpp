#include "netherlink/common/error.hpp"

#include <array>

namespace nl {

namespace {

struct ErrorCodeName {
    ErrorCode        code;
    std::string_view name;
};

constexpr std::array kErrorCodeNames{
    ErrorCodeName{ErrorCode::internal_error, "internal_error"},
    ErrorCodeName{ErrorCode::invalid_argument, "invalid_argument"},
    ErrorCodeName{ErrorCode::not_implemented, "not_implemented"},
    ErrorCodeName{ErrorCode::protocol_error, "protocol_error"},
    ErrorCodeName{ErrorCode::frame_too_large, "frame_too_large"},
    ErrorCodeName{ErrorCode::transport_not_available, "transport_not_available"},
    ErrorCodeName{ErrorCode::daemon_unavailable, "daemon_unavailable"},
    ErrorCodeName{ErrorCode::device_not_paired, "device_not_paired"},
    ErrorCodeName{ErrorCode::device_offline, "device_offline"},
    ErrorCodeName{ErrorCode::game_not_running, "game_not_running"},
    ErrorCodeName{ErrorCode::game_world_not_ready, "game_world_not_ready"},
    ErrorCodeName{ErrorCode::timeout, "timeout"},
    ErrorCodeName{ErrorCode::python_exception, "python_exception"},
    ErrorCodeName{ErrorCode::needs_user_action, "needs_user_action"},
};

constexpr auto makeAllCodes() {
    std::array<ErrorCode, kErrorCodeNames.size()> codes{};
    for (std::size_t index = 0; index < kErrorCodeNames.size(); ++index) {
        codes[index] = kErrorCodeNames[index].code;
    }
    return codes;
}

constexpr auto kAllCodes = makeAllCodes();

} // namespace

std::string_view toString(const ErrorCode code) noexcept {
    for (const auto& entry : kErrorCodeNames) {
        if (entry.code == code) {
            return entry.name;
        }
    }
    return "internal_error";
}

std::optional<ErrorCode> errorCodeFromString(const std::string_view text) noexcept {
    for (const auto& entry : kErrorCodeNames) {
        if (entry.name == text) {
            return entry.code;
        }
    }
    return std::nullopt;
}

std::span<const ErrorCode> allErrorCodes() noexcept {
    return kAllCodes;
}

} // namespace nl

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace nl {

// 跨进程、跨设备稳定的错误码。字符串形式（toString）是对外契约：
// CLI 的 error.code、JSON-RPC 的 error.data.code 都使用它，新增只能追加，不能改名。
enum class ErrorCode : std::uint16_t {
    internal_error,
    invalid_argument,
    not_implemented,
    protocol_error,
    frame_too_large,
    transport_not_available,
    daemon_unavailable,
    device_not_paired,
    device_offline,
    game_not_running,
    game_world_not_ready,
    timeout,
    python_exception,
    needs_user_action,
};

[[nodiscard]] std::string_view toString(ErrorCode code) noexcept;
[[nodiscard]] std::optional<ErrorCode> errorCodeFromString(std::string_view text) noexcept;
[[nodiscard]] std::span<const ErrorCode> allErrorCodes() noexcept;

struct Error {
    ErrorCode   code = ErrorCode::internal_error;
    std::string message;
    std::string hint;
    bool        retryable       = false;
    bool        needsUserAction = false;
};

[[nodiscard]] inline Error makeError(ErrorCode code, std::string message, std::string hint = {}) {
    Error error;
    error.code            = code;
    error.message         = std::move(message);
    error.hint            = std::move(hint);
    error.needsUserAction = code == ErrorCode::needs_user_action;
    return error;
}

// C++20 没有 std::expected，这里提供最小的结果类型。
template <class T>
class [[nodiscard]] Result {
    static_assert(!std::is_same_v<std::remove_cvref_t<T>, Error>, "Result<Error> is ambiguous");

public:
    Result(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    Result(Error error) : storage_(std::in_place_index<1>, std::move(error)) {}

    [[nodiscard]] bool ok() const noexcept { return storage_.index() == 0; }
    explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] T&       value() &       { return std::get<0>(storage_); }
    [[nodiscard]] const T& value() const&  { return std::get<0>(storage_); }
    [[nodiscard]] T&&      value() &&      { return std::get<0>(std::move(storage_)); }

    [[nodiscard]] const Error& error() const& { return std::get<1>(storage_); }
    [[nodiscard]] Error&&      error() &&     { return std::get<1>(std::move(storage_)); }

private:
    std::variant<T, Error> storage_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    Result() = default;
    Result(Error error) : error_(std::move(error)) {}

    [[nodiscard]] bool ok() const noexcept { return !error_.has_value(); }
    explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] const Error& error() const& { return *error_; }
    [[nodiscard]] Error&&      error() &&     { return std::move(*error_); }

private:
    std::optional<Error> error_;
};

} // namespace nl

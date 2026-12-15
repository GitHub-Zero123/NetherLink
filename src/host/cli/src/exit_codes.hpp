#pragma once

#include <nlohmann/json.hpp>

namespace nl::cli {

// 退出码是对 agent 的契约，只能追加，不能改变已有含义。
namespace exit_code {
inline constexpr int success           = 0;
inline constexpr int failure           = 1;
inline constexpr int usage             = 2;
inline constexpr int link_unavailable  = 3;
inline constexpr int game_state        = 4;
inline constexpr int timeout           = 5;
inline constexpr int python_exception  = 6;
inline constexpr int needs_user_action = 10;
} // namespace exit_code

[[nodiscard]] nlohmann::json exitCodeTable();

} // namespace nl::cli

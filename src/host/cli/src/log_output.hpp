#pragma once

#include "netherlink/cli/spec.hpp"

#include <filesystem>

namespace nl::cli {

void pruneLogs(const std::filesystem::path& home);

// 同一输出策略覆盖普通读取、等待命中和等待超时的 recent。保留游标和错误语义。
Result<CommandOutcome> deliverLogs(CommandOutcome outcome, const std::filesystem::path& home, std::string_view mode);

} // namespace nl::cli

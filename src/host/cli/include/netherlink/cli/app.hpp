#pragma once

#include "netherlink/cli/spec.hpp"
#include "netherlink/common/error.hpp"

#include <ostream>
#include <span>
#include <string>

namespace nl::cli {

// 解析结果：命令名为空表示只给了全局选项（例如单独的 --version / --help）。
[[nodiscard]] Result<ParsedArgs> parseArgs(std::span<const std::string> args);

[[nodiscard]] int exitCodeFor(ErrorCode code) noexcept;

// CLI 主入口。args 不含程序名；所有文本均为 UTF-8。返回进程退出码。
int run(std::span<const std::string> args, std::ostream& out, std::ostream& err, const Environment& environment);

} // namespace nl::cli

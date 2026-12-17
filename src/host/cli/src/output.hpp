#pragma once

#include "netherlink/cli/spec.hpp"
#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <ostream>
#include <string_view>

namespace nl::cli {

// 输出契约：
// - JSON 模式：stdout 只输出一个 JSON 对象（成功与失败都是），stderr 不输出任何内容；
// - 人类模式：结果写 stdout，错误与提示写 stderr。
struct OutputOptions {
    bool                      json = false;
    std::chrono::milliseconds elapsed{0};
};

void writeSuccess(
    std::ostream& out, std::string_view command, const nlohmann::json& data, const HumanFormatter& human,
    const OutputOptions& options
);

void writeFailure(
    std::ostream& out, std::ostream& err, std::string_view command, const Error& error, const OutputOptions& options,
    const FailureDetails& details = {}
);

[[nodiscard]] nlohmann::json errorToJson(const Error& error, const FailureDetails& details = {});

// 非 Windows 交互终端上渲染配对二维码；Windows（桌面窗口）或非终端/无色模式下为空操作。
void printTerminalQr(const nlohmann::json& data, std::ostream& err);

} // namespace nl::cli

#pragma once

#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace nl::host { struct DaemonInfo; }
namespace nl::cli {

// 命令表是 CLI 的唯一事实来源：参数解析、`nlk help`、`nlk schema --json` 都从这里生成，
// 保证给 agent 看的描述和实际行为一致。

struct OptionSpec {
    std::string              name;          // 长选项名，不含 "--"
    char                     shortName = 0; // 0 表示没有短选项
    std::string              valueName;     // 为空表示布尔开关
    std::string              help;
    std::vector<std::string> choices;       // 非空时限制取值
    bool                     repeatable = false;

    [[nodiscard]] bool isFlag() const noexcept { return valueName.empty(); }
};

struct PositionalSpec {
    std::string              name;
    std::string              help;
    bool                     required = false;
    std::vector<std::string> choices;
    bool                     variadic = false; // 只能用于最后一个：接收剩下的全部参数
};

struct ParsedArgs {
    std::string                                                   command;
    std::map<std::string, std::vector<std::string>, std::less<>> options;
    std::vector<std::string>                                      positionals;

    [[nodiscard]] bool                       has(std::string_view name) const;
    [[nodiscard]] std::optional<std::string> value(std::string_view name) const;
};

struct Environment {
    // 读取环境变量；测试中可注入。
    std::function<std::optional<std::string>(std::string_view)> get;
    bool desktop = false;
};

struct Context {
    bool               json = false;
    const Environment* environment = nullptr;
    std::function<void(const host::DaemonInfo&)> onConnected;
};

// 失败时的附加信息（design.md §4.5）：接着执行的命令、需要用户做的事、失败时仍有意义的数据。
struct FailureDetails {
    std::string              then;
    std::vector<std::string> userSteps;
    nlohmann::json           data = nullptr;
};

struct CommandOutcome {
    nlohmann::json data     = nlohmann::json::object();
    int            exitCode = 0; // 例如 exec 中用户代码抛出异常：ok=true 但退出码为 6
    // 有值时按失败输出（error + details），退出码由错误码决定。用于需要带 data / then / user_steps 的失败。
    std::optional<Error> failure;
    FailureDetails       details;
};

using CommandHandler = std::function<Result<CommandOutcome>(const ParsedArgs&, Context&)>;
using HumanFormatter = std::function<void(const nlohmann::json& data, std::ostream& out)>;

struct CommandSpec {
    std::string                 name;
    std::string                 summary;
    std::vector<OptionSpec>     options;
    std::vector<PositionalSpec> positionals;
    std::string                 milestone; // 计划可用的里程碑，例如 "M1"
    CommandHandler              handler;   // 为空表示本构建尚未提供
    HumanFormatter              human;     // 为空时按缩进 JSON 输出

    [[nodiscard]] bool available() const noexcept { return static_cast<bool>(handler); }
};

[[nodiscard]] const std::vector<OptionSpec>&  globalOptions();
[[nodiscard]] const std::vector<CommandSpec>& commands();
[[nodiscard]] const CommandSpec*              findCommand(std::string_view name);

[[nodiscard]] nlohmann::json commandSchema(const CommandSpec& command);
[[nodiscard]] nlohmann::json fullSchema();
[[nodiscard]] std::string    usageText(const CommandSpec* command); // nullptr 表示总览

} // namespace nl::cli

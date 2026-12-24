#pragma once
#include "workspace.hpp"

namespace nl::gui {

    // 一条用户操作的结果：状态栏一行，展开后是可读详情。
    struct Report {
        enum class State { Done, Warn, Failed };
        State       state = State::Done;
        std::string summary, detail;
        bool        open = false; // 结果本身就是用户要看的内容，或需要处理时自动展开
    };

    // 日志读取和设备刷新在后台完成，不占任务状态栏。
    bool        quietCommand(const std::string& command);
    std::string taskTitle(const Args& args);
    Report      describe(const std::string& command, int code, const Json& payload);
    // 同步计划里会删除或停用的内容；为空表示只新增或覆盖，无需确认。
    std::string destructiveChanges(const Json& plan);

} // namespace nl::gui

#pragma once

#include "netherlink/cli/spec.hpp"

namespace nl::cli {

// 需要 daemon 的命令的处理器（实现见 session_commands.cpp），由命令表引用。
struct SessionHandlers {
    CommandHandler daemon;
    CommandHandler devices;
    CommandHandler pair;
    CommandHandler launch;
    CommandHandler stop;
    CommandHandler wait;
    CommandHandler status;
    CommandHandler exec;
    CommandHandler logs;
    CommandHandler call;
    CommandHandler reload;
    CommandHandler sync;
    HumanFormatter humanStatus;
    HumanFormatter humanExec;
    HumanFormatter humanLogs;
    HumanFormatter humanReload;
    HumanFormatter humanSync;
};

[[nodiscard]] SessionHandlers sessionHandlers();

} // namespace nl::cli

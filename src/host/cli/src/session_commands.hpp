#pragma once

#include "netherlink/cli/spec.hpp"

namespace nl::cli {

// 需要 daemon 的命令的处理器（实现见 session_commands.cpp），由命令表引用。
struct SessionHandlers {
    CommandHandler daemon;
    CommandHandler devices;
    CommandHandler pair;
    CommandHandler usb;
    CommandHandler launch;
    CommandHandler stop;
    CommandHandler wait;
    CommandHandler status;
    CommandHandler exec;
    CommandHandler automation;
    CommandHandler logs;
    CommandHandler call;
    CommandHandler reload;
    CommandHandler sync;
    CommandHandler world;
    CommandHandler shot;
    CommandHandler test;
    CommandHandler profile;
    CommandHandler fps;
    HumanFormatter humanStatus;
    HumanFormatter humanExec;
    HumanFormatter humanLogs;
    HumanFormatter humanReload;
    HumanFormatter humanSync;
    HumanFormatter humanWorld;
    HumanFormatter humanShot;
    HumanFormatter humanTest;
    HumanFormatter humanUsb;
    HumanFormatter humanPair;
    HumanFormatter humanProfile;
    HumanFormatter humanFps;
};

[[nodiscard]] SessionHandlers sessionHandlers();

} // namespace nl::cli

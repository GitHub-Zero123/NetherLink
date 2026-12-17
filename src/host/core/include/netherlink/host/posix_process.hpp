#pragma once

#include "netherlink/common/error.hpp"

#include <filesystem>

namespace nl::host {

// 直接传 argv，不通过 shell。后台服务脱离终端；ADB 调用由父进程限时等待。
Result<void> spawnDaemonProcess(const std::filesystem::path& executable);

} // namespace nl::host

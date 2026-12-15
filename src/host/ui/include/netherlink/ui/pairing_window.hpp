#pragma once

#include "netherlink/common/error.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace nl::ui {

// PC 桌面上的配对窗口（design.md §6.2）：电脑名、确认码、二维码、剩余时间、取消。
// 只用 Windows 自带组件（Win32、Direct2D、DirectWrite、DWM、WIC），不引入第三方 UI 库。
// nlk 的输出只给 AI 看，所以要让人看到的东西由 daemon 弹这个窗口展示。

enum class PairingState {
    waiting, // 等待手机确认
    paired,  // 已配对，稍后自动关闭
    expired, // 配对窗口已超时
};

enum class Theme {
    system,
    light,
    dark,
};

struct PairingView {
    std::string          pcName;     // UTF-8
    std::string          address;    // 例如 192.168.1.10:47100
    std::string          code;       // 确认码，例如 4821
    std::string          pairUri;    // 二维码内容
    std::chrono::seconds remaining{300};
    PairingState         state = PairingState::waiting;
    std::string          deviceName; // paired 时显示
};

class PairingWindow {
public:
    // 在独立的 UI 线程上打开窗口。用户点"取消"、关闭按钮或按 Esc 时，在 UI 线程上回调 onCancel，随后窗口关闭。
    static Result<std::unique_ptr<PairingWindow>> open(PairingView view, Theme theme, std::function<void()> onCancel);

    virtual ~PairingWindow() = default; // 析构时关闭窗口并等待 UI 线程结束

    virtual void update(PairingView view) = 0; // 线程安全
    virtual void close()                  = 0; // 线程安全
    virtual void waitClosed()             = 0; // 阻塞到窗口关闭
};

// 把窗口内容离屏渲染为 PNG（不需要桌面），用于无桌面环境和界面检查。
Result<void> renderPairingPng(const PairingView& view, Theme theme, const std::filesystem::path& file, float scale = 2.0F);

} // namespace nl::ui

// nl_pairing_window_demo：用示例数据显示配对窗口，或导出 PNG（开发 NetherLink 本身用）。
//
//   nl_pairing_window_demo [--theme system|light|dark] [--state waiting|paired|expired] [--simulate]
//   nl_pairing_window_demo --png out.png [--scale 2] [--theme ...] [--state ...]
//   --uri <配对 URI> / --address <显示的地址>：替换示例数据（例如生成手机可实际连接的二维码）
//
// --simulate：等待 8 秒后模拟手机确认，切换到"已配对"并自动关闭。

#include "netherlink/ui/pairing_window.hpp"

#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length, nullptr, nullptr);
    return out;
}

std::string computerName() {
    wchar_t buffer[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD   size = MAX_COMPUTERNAME_LENGTH + 1;
    return GetComputerNameW(buffer, &size) ? narrow(buffer) : std::string("DESKTOP");
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int     argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args(argv + 1, argv + argc);
    LocalFree(argv);

    nl::ui::Theme theme = nl::ui::Theme::system;
    nl::ui::PairingView view;
    view.pcName  = computerName();
    view.address = "192.168.1.10:47100";
    view.code    = "482193";
    // 与 design.md §6.2 的配对 URI 格式一致（示例公钥与令牌）
    view.pairUri = "netherlink://pair?v=1&pk=K3M7Q2XWJ5V4R8T6N9P2D5F7H3L6B8C4Z2Y5W7S9A3E6G8U4J2M5&ep=nl+tcp://192.168.1.10:47100&ot=7Q4M2K9X5V3R8T6W";
    view.remaining = std::chrono::seconds(300);
    std::wstring png;
    float        scale    = 2.0F;
    bool         simulate = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto next = [&]() { return i + 1 < args.size() ? args[++i] : std::wstring(); };
        if (args[i] == L"--theme") {
            const auto value = next();
            theme = value == L"dark" ? nl::ui::Theme::dark : value == L"light" ? nl::ui::Theme::light : nl::ui::Theme::system;
        } else if (args[i] == L"--state") {
            const auto value = next();
            if (value == L"paired") {
                view.state      = nl::ui::PairingState::paired;
                view.deviceName = "Xiaomi 14";
            } else if (value == L"expired") {
                view.state = nl::ui::PairingState::expired;
            }
        } else if (args[i] == L"--uri") {
            view.pairUri = narrow(next());
        } else if (args[i] == L"--address") {
            view.address = narrow(next());
        } else if (args[i] == L"--png") {
            png = next();
        } else if (args[i] == L"--scale") {
            scale = std::stof(next());
        } else if (args[i] == L"--simulate") {
            simulate = true;
        }
    }

    if (!png.empty()) {
        return nl::ui::renderPairingPng(view, theme, png, scale) ? 0 : 1;
    }

    auto window = nl::ui::PairingWindow::open(view, theme, [] {});
    if (!window) {
        MessageBoxW(nullptr, L"无法打开配对窗口", L"NetherLink", MB_ICONERROR);
        return 1;
    }
    if (simulate) {
        std::thread([&window, view]() mutable {
            std::this_thread::sleep_for(std::chrono::seconds(8));
            view.state      = nl::ui::PairingState::paired;
            view.deviceName = "Xiaomi 14";
            window.value()->update(view);
        }).detach();
    }
    window.value()->waitClosed();
    return 0;
}

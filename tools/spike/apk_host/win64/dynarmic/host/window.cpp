#include "window.hpp"
#include <dwmapi.h>
#include <cwchar>
#include <stdexcept>

namespace apk {
    namespace {
        constexpr wchar_t className[] = L"NetherLink.ApkHost.Window";
        constexpr UINT    updateTitle = WM_APP + 1, releaseWindow = WM_APP + 2;

        // Follow the same application preference as nlk_gui. DWM owns the
        // caption colors (including high contrast), not the EGL client area.
        void applyCaptionTheme(HWND handle) {
            HIGHCONTRASTW contrast{sizeof(HIGHCONTRASTW)};
            DWORD         light = 1, size = sizeof(light);
            const BOOL    dark = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)
                              && !(contrast.dwFlags & HCF_HIGHCONTRASTON)
                              && RegGetValueW(
                                     HKEY_CURRENT_USER,
                                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                                     L"AppsUseLightTheme",
                                     RRF_RT_REG_DWORD,
                                     nullptr,
                                     &light,
                                     &size
                                 ) == ERROR_SUCCESS
                              && !light;
            if (SUCCEEDED(DwmSetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark)))
                && IsWindowVisible(handle))
                RedrawWindow(handle, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_NOCHILDREN);
        }
    } // namespace

    Window::Window() {
        std::promise<HWND> ready;
        auto               result = ready.get_future();
        ui                        = std::thread(&Window::pump, this, std::move(ready));
        hwnd                      = result.get();
        if (!hwnd) {
            ui.join();
            throw std::runtime_error("cannot create the 1280x720 Win32 window");
        }
    }
    Window::~Window() {
        // ANGLE must release its swap chain before the owner destroys the HWND.
        PostMessageW(hwnd, releaseWindow, 0, 0);
        ui.join();
    }
    void Window::update(unsigned frames, unsigned fpsTenths) { PostMessageW(hwnd, updateTitle, frames, fpsTenths); }
    LRESULT CALLBACK Window::proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        if (msg == WM_NCCREATE) {
            auto info = reinterpret_cast<CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(info->lpCreateParams));
        }
        auto self = reinterpret_cast<Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            applyCaptionTheme(h);
            break;
        case WM_CLOSE:
            if (self) self->closing = true;
            ShowWindow(h, SW_HIDE);
            return 0;
        case releaseWindow:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            if (self) self->closing = true;
            PostQuitMessage(0);
            return 0;
        case updateTitle: {
            wchar_t title[128]{};
            swprintf_s(
                title,
                L"NetherLink  |  Win64 APK  |  1280 x 720  |  %u.%u FPS  |  frame %u",
                unsigned(l) / 10,
                unsigned(l) % 10,
                unsigned(w)
            );
            SetWindowTextW(h, title);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    void Window::pump(std::promise<HWND> ready) {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSW cls{};
        cls.lpfnWndProc   = proc;
        cls.hInstance     = GetModuleHandleW(nullptr);
        cls.lpszClassName = className;
        cls.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        if (!RegisterClassW(&cls)) {
            ready.set_value(nullptr);
            return;
        }
        constexpr DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
        RECT            rect{0, 0, 1280, 720};
        HWND            h = nullptr;
        if (AdjustWindowRectExForDpi(&rect, style, FALSE, 0, GetDpiForSystem())) {
            h = CreateWindowExW(
                0,
                className,
                L"NetherLink  |  Win64 APK  |  Loading...",
                style,
                CW_USEDEFAULT,
                CW_USEDEFAULT,
                rect.right - rect.left,
                rect.bottom - rect.top,
                nullptr,
                nullptr,
                cls.hInstance,
                this
            );
        }
        if (h) {
            RECT client{}, outer{};
            GetClientRect(h, &client);
            GetWindowRect(h, &outer);
            SetWindowPos(
                h,
                nullptr,
                0,
                0,
                outer.right - outer.left + 1280 - client.right,
                outer.bottom - outer.top + 720 - client.bottom,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
            );
            applyCaptionTheme(h);
            ShowWindow(h, SW_SHOWNOACTIVATE);
        }
        ready.set_value(h);
        if (h) {
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        UnregisterClassW(className, cls.hInstance);
    }
} // namespace apk

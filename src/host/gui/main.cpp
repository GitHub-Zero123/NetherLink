#include "desktop.hpp"
#include <RmlUi_Platform_Win32.h>
#include <RmlUi_Renderer_VK.h>
#include <dwmapi.h>
#include <objbase.h>
#include <windowsx.h>
#include <cmath>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace nl::embedded {
    std::string_view desktopMarkup() noexcept;
    std::string_view desktopIcons() noexcept;
} // namespace nl::embedded

namespace {
    using nl::gui::Desktop;
    struct Platform final : SystemInterface_Win32 {
        bool LogMessage(Rml::Log::Type level, const Rml::String& msg) override {
            OutputDebugStringW(RmlWin32::ConvertToUTF16(msg + "\n").c_str());
            if (trace && level <= Rml::Log::LT_WARNING) trace << msg << std::endl;
            return true;
        }
        std::ofstream trace;
    };
    // A single source key prevents an ever-growing texture-name table. RmlUi caches
    // the handle until an explicit capture replaces it; hidden views never upload.
    struct Renderer final : RenderInterface_VK {
        nl::gui::Preview   preview;
        Rml::TextureHandle LoadTexture(Rml::Vector2i& size, const Rml::String& source) override {
            if (source == "?icons") {
                auto icons = nl::gui::decodeIcons(nl::embedded::desktopIcons());
                if (icons.rgba.empty()) return {};
                size = {icons.width, icons.height};
                return GenerateTexture({icons.rgba.data(), icons.rgba.size()}, size);
            }
            if (source != "?device" || preview.rgba.empty()) return {};
            size = {preview.width, preview.height};
            return GenerateTexture({preview.rgba.data(), preview.rgba.size()}, size);
        }
    };
    struct Window {
        HWND                        handle = nullptr;
        Platform                    system;
        TextInputMethodEditor_Win32 ime;
        Renderer                    vk;
        Rml::Context*               context = nullptr;
        std::unique_ptr<Desktop>    desktop;
        bool                        running = true, dirty = true, resize = true;
        unsigned                    draws = 0;
        void                        corners(bool maximized) const {
            // Let DWM clip the swapchain and shadow together. A window region disables
            // native antialiasing and leaves jagged corners on high-DPI monitors.
            constexpr DWORD cornerPreference = 33;                  // DWMWA_WINDOW_CORNER_PREFERENCE
            const DWORD     preference       = maximized ? 1u : 2u; // DONOTROUND / ROUND
            DwmSetWindowAttribute(handle, cornerPreference, &preference, sizeof(preference));
        }
        void draw() {
            RECT rc{};
            GetClientRect(handle, &rc);
            if (rc.right <= 0 || rc.bottom <= 0 || IsIconic(handle)) return;
            const auto dpi = GetDpiForWindow(handle) / 96.f;
            if (resize || !vk.IsSwapchainValid()) {
                resize = false;
                vk.SetViewport(rc.right, rc.bottom);
                context->SetDimensions({rc.right, rc.bottom});
                context->SetDensityIndependentPixelRatio(dpi);
            }
            if (!vk.IsSwapchainValid()) return;
            desktop->update(dpi);
            vk.BeginFrame();
            // Dynamic scissor must be defined before the first un-clipped draw.
            vk.EnableScissorRegion(false);
            context->Render();
            vk.EndFrame();
            ++draws;
        }
        void loop() {
            double next = INFINITY;
            while (running) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        running = false;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                    desktop->dispatch();
                    if (!running) break;
                }
                if (!running) break;
                if (!IsIconic(handle) && (dirty || system.GetElapsedTime() >= next)) {
                    dirty = false;
                    draw();
                    next = system.GetElapsedTime() + context->GetNextUpdateDelay();
                    if (!vk.IsSwapchainValid()) next = INFINITY;
                }
                if (dirty && !IsIconic(handle)) continue;
                DWORD timeout = INFINITE;
                if (!IsIconic(handle) && std::isfinite(next))
                    timeout = static_cast<DWORD>(
                        std::clamp(std::ceil((next - system.GetElapsedTime()) * 1000), 0., double(INFINITE - 1))
                    );
                MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
        }
    };
    Window* app = nullptr;

    // A swapchain capture cannot see a second non-client title bar. Check the
    // Win32 frame against the rendered header, both before and after resize.
    void checkFrame(Window& w, Rml::ElementDocument& doc) {
        RECT  outer{}, client{};
        POINT origin{};
        if (!GetWindowRect(w.handle, &outer) || !GetClientRect(w.handle, &client) || !ClientToScreen(w.handle, &origin))
            throw std::runtime_error("Cannot measure Win32 frame");
        const auto style   = GetWindowLongPtrW(w.handle, GWL_STYLE);
        const auto caption = origin.y - outer.top;
        w.system.trace << "Win32: " << client.right << " x " << client.bottom << ", top inset " << caption
                       << " px, caption " << ((style & WS_CAPTION) != 0) << std::endl;
        if ((style & WS_CAPTION) != 0 || caption != 0 || origin.x != outer.left
            || client.bottom != outer.bottom - outer.top || client.right != outer.right - outer.left)
            throw std::runtime_error("Unexpected non-client frame");
        auto*      search = doc.GetElementById("searchBox");
        const auto box    = search->GetAbsoluteOffset(Rml::BoxArea::Border);
        if (std::abs(box.x + search->GetOffsetWidth() / 2 - client.right / 2.f)
            > MulDiv(5, GetDpiForWindow(w.handle), 96))
            throw std::runtime_error("Header search is not centered");
        if (SendMessageW(w.handle, WM_NCHITTEST, 0, MAKELPARAM(origin.x + int(box.x) - 20, origin.y + int(box.y) + 16))
            != HTCAPTION)
            throw std::runtime_error("No drag area before search");
        for (auto id : {"query", "min", "max", "close", "github"}) {
            auto*      button = doc.GetElementById(id);
            auto       p      = button->GetAbsoluteOffset(Rml::BoxArea::Border);
            const int  x = int(p.x + button->GetOffsetWidth() / 2), y = int(p.y + button->GetOffsetHeight() / 2);
            const auto hit      = SendMessageW(w.handle, WM_NCHITTEST, 0, MAKELPARAM(origin.x + x, origin.y + y));
            const auto expected = std::string_view(id) == "max" ? HTMAXBUTTON : HTCLIENT;
            if (hit != expected || x >= client.right)
                throw std::runtime_error(std::string("Invalid header hit target: ") + id);
        }
    }

    bool surface(VkInstance instance, VkSurfaceKHR* out) {
        VkWin32SurfaceCreateInfoKHR info{};
        info.sType     = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        info.hinstance = GetModuleHandleW(nullptr);
        info.hwnd      = app->handle;
        return vkCreateWin32SurfaceKHR(instance, &info, nullptr, out) == VK_SUCCESS;
    }

    LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto& win = *app;
        auto* ui  = win.desktop.get();
        switch (msg) {
        case WM_NCCALCSIZE:
            // WM_CREATE uses the simple RECT form (wp == 0). Letting DefWindowProc
            // handle it leaves a native caption above the first Vulkan surface.
            if (wp && IsZoomed(hwnd)) {
                MONITORINFO mi{sizeof(MONITORINFO)};
                if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
                    reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0] = mi.rcWork;
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* info           = reinterpret_cast<MINMAXINFO*>(lp);
            auto  dpi            = GetDpiForWindow(hwnd);
            info->ptMinTrackSize = {MulDiv(960, dpi, 96), MulDiv(560, dpi, 96)};
            return 0;
        }
        case WM_NCHITTEST: {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            RECT rect;
            GetClientRect(hwnd, &rect);
            if (!IsZoomed(hwnd)) {
                const auto dpi    = GetDpiForWindow(hwnd);
                int        gap    = MulDiv(5, dpi, 96);
                const int  corner = MulDiv(13, dpi, 96);
                bool       l = p.x < gap, r = p.x >= rect.right - gap;
                if ((l || r || p.y < gap || p.y >= rect.bottom - gap) && (p.x < corner || p.x >= rect.right - corner)) {
                    if (p.y < corner) return p.x < corner ? HTTOPLEFT : HTTOPRIGHT;
                    if (p.y >= rect.bottom - corner) return p.x < corner ? HTBOTTOMLEFT : HTBOTTOMRIGHT;
                }
                if (p.y < gap) return l ? HTTOPLEFT : r ? HTTOPRIGHT : HTTOP;
                if (p.y >= rect.bottom - gap) return l ? HTBOTTOMLEFT : r ? HTBOTTOMRIGHT : HTBOTTOM;
                if (l || r) return l ? HTLEFT : HTRIGHT;
            }
            return ui ? ui->hit(p.x, p.y) : HTCLIENT;
        }
        case WM_NCLBUTTONDBLCLK:
            if (wp == HTCAPTION) {
                ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            break;
        case WM_NCLBUTTONDOWN:
            if (wp == HTMAXBUTTON) {
                ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT paint;
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            win.dirty = true;
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            win.resize = win.dirty = true;
            if (win.handle && wp != SIZE_MINIMIZED) win.corners(wp == SIZE_MAXIMIZED);
            if (ui) ui->visible(wp != SIZE_MINIMIZED);
            return 0;
        case WM_DPICHANGED: {
            auto* rect = reinterpret_cast<RECT*>(lp);
            SetWindowPos(
                hwnd,
                nullptr,
                rect->left,
                rect->top,
                rect->right - rect->left,
                rect->bottom - rect->top,
                SWP_NOZORDER | SWP_NOACTIVATE
            );
            win.resize = win.dirty = true;
            return 0;
        }
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
            if (ui) ui->theme();
            win.dirty = true;
            break;
        case WM_TIMER:
            if (ui && wp == 1) {
                ui->tick();
                return 0;
            }
            break;
        case nl::gui::messageData:
            if (ui) ui->receive();
            win.dirty = true;
            return 0;
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
            if (ui) ui->cancelDrag();
            break;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            win.dirty = true;
            if (ui && !win.ime.IsComposing() && ui->key(wp)) return 0;
            break;
        case WM_LBUTTONDBLCLK:
            if (ui && ui->mouse(WM_LBUTTONDOWN, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;
            msg = WM_LBUTTONDOWN;
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            win.dirty = true;
            if (ui && ui->mouse(msg, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;
            break;
        case WM_CLOSE:
            win.running = false;
            return 0;
        }
        if (ui) {
            if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || (msg >= WM_KEYFIRST && msg <= WM_KEYLAST)
                || (msg >= WM_IME_STARTCOMPOSITION && msg <= WM_IME_COMPOSITION) || msg == WM_MOUSELEAVE)
                win.dirty = true;
            if (!RmlWin32::WindowProcedure(win.context, win.ime, hwnd, msg, wp, lp)) return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    int run(HINSTANCE instance, bool smoke) {
        auto owner = std::make_unique<Window>();
        app        = owner.get();
        auto& w    = *app;
        if (smoke) w.system.trace.open("gui-smoke.log");
        if (smoke) SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSW wc{};
        wc.hInstance     = instance;
        wc.lpfnWndProc   = procedure;
        wc.lpszClassName = L"NetherLink.Workbench";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon         = LoadIconW(instance, MAKEINTRESOURCEW(101));
        wc.style         = CS_DBLCLKS;
        if (!RegisterClassW(&wc)) throw std::runtime_error("Cannot register Win32 window");
        const UINT dpi = GetDpiForSystem();
        RECT       work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int       width  = std::min<int>(MulDiv(1160, dpi, 96), work.right - work.left);
        const int       height = std::min<int>(MulDiv(738, dpi, 96), work.bottom - work.top);
        constexpr DWORD style  = WS_POPUP | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
        w.handle               = CreateWindowExW(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            L"NetherLink",
            style,
            work.left + (work.right - work.left - width) / 2,
            work.top + (work.bottom - work.top - height) / 2,
            width,
            height,
            nullptr,
            nullptr,
            instance,
            nullptr
        );
        if (!w.handle) throw std::runtime_error("Cannot create Win32 window");
        MARGINS margins{1, 1, 1, 1};
        DwmExtendFrameIntoClientArea(w.handle, &margins);
        SetWindowPos(
            w.handle,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
        );
        w.corners(false);
        w.system.SetWindow(w.handle);
        auto module = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) throw std::runtime_error("未找到 Vulkan 运行库。请更新显卡驱动，或继续使用 nlk.exe。");
        if (!w.vk.Initialize({VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_EXTENSION_NAME}, surface))
            throw std::runtime_error("Vulkan 初始化失败");
        Rml::SetSystemInterface(&w.system);
        Rml::SetRenderInterface(&w.vk);
        Rml::SetTextInputHandler(&w.ime);
        if (!Rml::Initialise()) throw std::runtime_error("RmlUi 初始化失败");
        wchar_t dir[MAX_PATH]{};
        GetWindowsDirectoryW(dir, MAX_PATH);
        auto font = [&](const char* name, const char* family, bool bold = false, bool fallback = false) {
            return Rml::LoadFontFace(
                RmlWin32::ConvertToUTF8(dir) + "/Fonts/" + name,
                family,
                Rml::Style::FontStyle::Normal,
                bold ? Rml::Style::FontWeight::Bold : Rml::Style::FontWeight::Normal,
                fallback
            );
        };
        font("segoeui.ttf", "ui");
        font("segoeuib.ttf", "ui", true);
        font("consola.ttf", "code");
        if (!font("msyh.ttc", "chinese", false, true)) font("simsun.ttc", "chinese", false, true);
        font("seguisym.ttf", "symbol", false, true);
        RECT rect{};
        GetClientRect(w.handle, &rect);
        w.context = Rml::CreateContext("desktop", {rect.right, rect.bottom});
        if (!w.context) throw std::runtime_error("RmlUi context failed");
        auto* doc = w.context->LoadDocumentFromMemory(std::string(nl::embedded::desktopMarkup()), "desktop.rml");
        if (!doc) throw std::runtime_error("Cannot load desktop document");
        w.desktop = std::make_unique<Desktop>(w.handle, *w.context, *doc, w.vk.preview, smoke);
        doc->Show();
        if (smoke) {
            DWORD corners = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(w.handle, 33, &corners, sizeof(corners)))) {
                w.system.trace << "DWM corner preference: " << corners << std::endl;
                if (corners != 2) throw std::runtime_error("Rounded corners not requested");
            }
            w.draw();
            checkFrame(w, *doc);
            w.desktop->stress();
            w.draw();
            auto*      view   = doc->GetElementById("logView");
            const auto extent = view->GetScrollHeight() - view->GetClientHeight();
            if (extent < 2000000 || std::abs(view->GetScrollTop() - extent) > 1)
                throw std::runtime_error("Initial log tail not visible");
            view->SetScrollTop(extent / 2);
            w.draw();
            auto baseline = w.desktop->logBindings();
            auto count    = w.desktop->logViews();
            for (int i = 0; i < 60; ++i) {
                view->SetScrollTop(view->GetScrollTop() + std::round(25.f * GetDpiForWindow(w.handle) / 96));
                w.draw();
            }
            const auto changed = w.desktop->logBindings() - baseline;
            w.system.trace << "100000 rows / " << count << " views / " << changed << " rebinds for 60 scrolls"
                           << std::endl;
            if (changed != 60 || count != w.desktop->logViews()) throw std::runtime_error("Pool reuse failed");
            w.desktop->action("latest");
            w.draw();
            for (int tab : {1, 2, 3, 4, 0}) {
                w.desktop->action("tab" + std::to_string(tab));
                w.draw();
            }
            auto click = [&](const char* id) {
                auto*      button = doc->GetElementById(id);
                const auto p      = button->GetAbsoluteOffset(Rml::BoxArea::Border);
                w.context->ProcessMouseMove(
                    int(p.x + button->GetOffsetWidth() / 2),
                    int(p.y + button->GetOffsetHeight() / 2),
                    0
                );
                w.context->ProcessMouseButtonDown(0, 0);
                w.context->ProcessMouseButtonUp(0, 0);
                w.desktop->dispatch();
                w.draw();
            };
            click("new");
            click("addPath");
            if (!doc->GetElementById("path0")) throw std::runtime_error("Add path interaction failed");
            click("cancel");
            click("theme");
            click("localSearch");
            if (doc->GetElementById("filterBar")->IsClassSet("hidden")) throw std::runtime_error("Log search failed");
            click("clearFilter");
            if (!doc->GetElementById("filterBar")->IsClassSet("hidden"))
                throw std::runtime_error("Log search did not close");
            click("errors");
            if (view->GetScrollHeight() > extent / 2) throw std::runtime_error("Log error filter failed");
            click("errors");
            SetWindowPos(
                w.handle,
                nullptr,
                0,
                0,
                MulDiv(990, dpi, 96),
                MulDiv(650, dpi, 96),
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
            );
            w.draw();
            checkFrame(w, *doc);
            w.context->ProcessMouseLeave();
            w.draw();
            w.system.trace << "idle delay " << w.context->GetNextUpdateDelay() << std::endl;
            if (w.context->GetNextUpdateDelay() < 3600) throw std::runtime_error("Unexpected periodic redraw");
            // Exercise the same blocking pump used by the interactive window.
            auto         initial = w.draws;
            std::jthread stop([handle = w.handle] {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                PostMessageW(handle, WM_CLOSE, 0, 0);
            });
            w.loop();
            w.system.trace << "additional idle frames after initial paint: " << w.draws - initial - 1 << std::endl;
        } else {
            ShowWindow(w.handle, SW_SHOWNORMAL);
            w.loop();
        }
        w.desktop.reset();
        Rml::Shutdown();
        Rml::SetTextInputHandler(nullptr);
        w.vk.Shutdown();
        DestroyWindow(w.handle);
        FreeLibrary(module);
        return 0;
    }
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR args, int) {
    const bool smoke = std::wstring_view(args) == L"--smoke";
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = 1;
    try {
        result = run(instance, smoke);
    } catch (const std::exception& e) {
        if (smoke) std::ofstream("gui-smoke.log", std::ios::app) << e.what() << '\n';
        else MessageBoxW(nullptr, RmlWin32::ConvertToUTF16(e.what()).c_str(), L"NetherLink", MB_ICONERROR);
    }
    CoUninitialize();
    return result;
}

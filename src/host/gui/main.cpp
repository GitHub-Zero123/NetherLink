#include "desktop.hpp"
#include "smoke_tree.hpp"
#include "single_instance.hpp"
#include "platform_win32.hpp"
#include "font_file.hpp"
#include <RmlUi_Platform_Win32.h>
#include <RmlUi_Renderer_VK.h>
#include <dwmapi.h>
#include <objbase.h>
#include <windowsx.h>
#include <cmath>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <shellapi.h>

// Samples per pixel of the Vulkan target; defined by the generated renderer (Renderer.cmake).
extern int nlVulkanSamples;

namespace nl::embedded {
    std::string_view desktopMarkup() noexcept;
    std::string_view desktopIcons() noexcept;
} // namespace nl::embedded

namespace {
    using nl::gui::Desktop;
    using nl::gui::Key;
    using nl::gui::KeyPress;
    using nl::gui::Pointer;

    KeyPress keyPress(WPARAM k) {
        KeyPress press;
        switch (k) {
        case VK_ESCAPE: press.key = Key::Escape; break;
        case VK_RETURN: press.key = Key::Enter; break;
        case VK_SPACE: press.key = Key::Space; break;
        case VK_TAB: press.key = Key::Tab; break;
        case VK_UP: press.key = Key::Up; break;
        case VK_DOWN: press.key = Key::Down; break;
        case VK_LEFT: press.key = Key::Left; break;
        case VK_RIGHT: press.key = Key::Right; break;
        case VK_HOME: press.key = Key::Home; break;
        case VK_END: press.key = Key::End; break;
        case VK_F4: press.key = Key::F4; break;
        case VK_F5: press.key = Key::F5; break;
        case 'C': press.key = Key::C; break;
        case 'D': press.key = Key::D; break;
        case 'F': press.key = Key::F; break;
        case 'K': press.key = Key::K; break;
        case 'N': press.key = Key::N; break;
        case 'R': press.key = Key::R; break;
        default:
            if (k >= '1' && k <= '6') press.key = static_cast<Key>(int(Key::Digit1) + int(k - '1'));
        }
        press.control = press.command = GetKeyState(VK_CONTROL) < 0;
        press.alt                     = GetKeyState(VK_MENU) < 0;
        press.shift                   = GetKeyState(VK_SHIFT) < 0;
        return press;
    }
    Pointer pointer(UINT msg) {
        if (msg == WM_LBUTTONDOWN) return Pointer::Down;
        if (msg == WM_LBUTTONUP) return Pointer::Up;
        if (msg == WM_LBUTTONDBLCLK) return Pointer::DoubleClick;
        return Pointer::Move;
    }
    struct Platform final : SystemInterface_Win32 {
        HWND hwnd = nullptr;
        void SetMouseCursor(const Rml::String& name) override {
            if (name == "resize-horizontal") {
                auto cursor = LoadCursorW(nullptr, IDC_SIZEWE);
                SetCursor(cursor);
                SetClassLongPtrW(hwnd, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(cursor));
            } else SystemInterface_Win32::SetMouseCursor(name);
        }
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
        nl::gui::Win32Platform      host{handle};
        Platform                    system;
        TextInputMethodEditor_Win32 ime;
        Renderer                    vk;
        Rml::Context*               context = nullptr;
        std::unique_ptr<Desktop>    desktop;
        bool                        running = true, dirty = true, sizing = false, drawing = false;
        Rml::Vector2i               viewport{};
        UINT                        viewportDpi = 0;
        unsigned                    rebuilds    = 0;
        double                      next        = INFINITY;
        std::exception_ptr          paintError;
        std::optional<bool>         rounded;
        unsigned                    draws = 0;
        void                        corners(bool maximized) {
            if (rounded && *rounded == !maximized) return;
            rounded = !maximized;
            // Let DWM clip the swapchain and shadow together. A window region disables
            // native antialiasing and leaves jagged corners on high-DPI monitors.
            constexpr DWORD cornerPreference = 33;                  // DWMWA_WINDOW_CORNER_PREFERENCE
            const DWORD     preference       = maximized ? 1u : 2u; // DONOTROUND / ROUND
            DwmSetWindowAttribute(handle, cornerPreference, &preference, sizeof(preference));
        }
        bool draw() {
            RECT rc{};
            GetClientRect(handle, &rc);
            if (rc.right <= 0 || rc.bottom <= 0 || IsIconic(handle)) return false;
            const Rml::Vector2i size{rc.right, rc.bottom};
            const auto          dpi = GetDpiForWindow(handle);
            // DWM sends WM_SIZE for non-client changes too, including theme changes.
            // A same-size notification must not discard the last presented image.
            if (viewport != size || !vk.IsSwapchainValid()) {
                vk.SetViewport(size.x, size.y);
                ++rebuilds;
                if (!vk.IsSwapchainValid()) return false;
                viewport = size;
                context->SetDimensions(size);
            }
            if (viewportDpi != dpi) {
                viewportDpi = dpi;
                context->SetDensityIndependentPixelRatio(dpi / 96.f);
            }
            desktop->update(dpi / 96.f);
            vk.BeginFrame();
            if (!vk.IsSwapchainValid()) return false;
            // Dynamic scissor must be defined before the first un-clipped draw.
            vk.EnableScissorRegion(false);
            context->Render();
            vk.EndFrame();
            if (!vk.IsSwapchainValid()) return false;
            ++draws;
            return true;
        }
        void paint() {
            if (drawing || !running || IsIconic(handle)) return;
            drawing = true;
            dirty   = false;
            try {
                const double start = system.GetElapsedTime();
                if (draw()) {
                    // Short hover transitions should not introduce an unlimited render loop.
                    next = std::max(start + 1.0 / 120, system.GetElapsedTime() + context->GetNextUpdateDelay());
                } else {
                    // An out-of-date acquire/present produced no image. Keep one retry
                    // scheduled even if there is no more input after a resize.
                    next = system.GetElapsedTime() + 0.016;
                }
            } catch (...) {
                // This can run inside a Win32 modal resize loop.
                paintError = std::current_exception();
                running    = false;
            }
            drawing = false;
        }
        void loop() {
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
                if (!IsIconic(handle) && (dirty || system.GetElapsedTime() >= next)) paint();
                if (!running) break;
                if (dirty && !IsIconic(handle)) continue;
                DWORD timeout = INFINITE;
                if (!IsIconic(handle) && std::isfinite(next))
                    timeout = static_cast<DWORD>(
                        std::clamp(std::ceil((next - system.GetElapsedTime()) * 1000), 0., double(INFINITE - 1))
                    );
                MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
            if (paintError) std::rethrow_exception(paintError);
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
            // A window without a caption maximizes over the whole monitor. The shell then
            // takes it for a full screen application and greys out the taskbar, so keep the
            // window itself, not just its client area, on the work area.
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                const RECT& work    = mi.rcWork;
                info->ptMaxPosition = {work.left - mi.rcMonitor.left, work.top - mi.rcMonitor.top};
                info->ptMaxSize     = {work.right - work.left, work.bottom - work.top};
                // An auto-hidden taskbar takes no work area; leave it a row to reappear from.
                APPBARDATA bar{sizeof(APPBARDATA)};
                if (EqualRect(&work, &mi.rcMonitor) && (SHAppBarMessage(ABM_GETSTATE, &bar) & ABS_AUTOHIDE))
                    --info->ptMaxSize.y;
            }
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
            if (!ui) return HTCLIENT;
            const auto hit = ui->hit(p.x, p.y);
            return hit == nl::gui::Hit::Caption          ? HTCAPTION
                 : hit == nl::gui::Hit::MaximizeButton ? HTMAXBUTTON
                                                       : HTCLIENT;
        }
        case WM_NCLBUTTONDBLCLK:
            if (wp == HTCAPTION) {
                ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            break;
        // The maximize button answers the hit test as a system button, which is what brings up
        // snap layouts. The pointer over it then never reaches the client messages that drive
        // hover, so pass the non-client ones on.
        case WM_NCMOUSEMOVE:
            if (!ui) break;
            if (wp == HTMAXBUTTON) {
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &p);
                win.context->ProcessMouseMove(p.x, p.y, 0);
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE | TME_NONCLIENT, hwnd, 0};
                TrackMouseEvent(&track);
            } else win.context->ProcessMouseLeave();
            win.dirty = true;
            break;
        case WM_NCMOUSELEAVE: {
            // Moving on to the rest of the client area is reported by WM_MOUSEMOVE.
            POINT p{};
            RECT  client{};
            if (!ui || !GetCursorPos(&p)) break;
            const bool ours = WindowFromPoint(p) == hwnd;
            ScreenToClient(hwnd, &p);
            GetClientRect(hwnd, &client);
            if (!ours || !PtInRect(&client, p)) {
                win.context->ProcessMouseLeave();
                win.dirty = true;
            }
            break;
        }
        case WM_MOUSELEAVE: {
            if (!ui) break;
            win.dirty = true;
            RmlWin32::WindowProcedure(win.context, win.ime, hwnd, msg, wp, lp);
            // Moving onto the maximize button also leaves the client area; keep it lit.
            POINT p{};
            if (GetCursorPos(&p) && WindowFromPoint(p) == hwnd && ScreenToClient(hwnd, &p)
                && ui->hit(p.x, p.y) == nl::gui::Hit::MaximizeButton)
                win.context->ProcessMouseMove(p.x, p.y, 0);
            return 0;
        }
        case WM_NCLBUTTONDOWN:
            if (wp == HTMAXBUTTON) {
                ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT paint;
            BeginPaint(hwnd, &paint);
            win.dirty = true;
            // Also cover restore/maximize: the compositor can expose the client
            // area as soon as EndPaint returns.
            if (ui && (win.sizing || (IsWindowVisible(hwnd) && win.draws && !IsIconic(hwnd)))) win.paint();
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_ENTERSIZEMOVE:
            if (ui) ui->dismissPopups();
            win.sizing = true;
            return 0;
        case WM_EXITSIZEMOVE:
            win.sizing = false;
            win.dirty  = true;
            return 0;
        case WM_NCACTIVATE:
            if (ui && !wp) {
                ui->dismissPopups();
                win.dirty = true;
            }
            return DefWindowProcW(hwnd, msg, wp, -1);
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            win.dirty = true;
            if (win.handle && wp != SIZE_MINIMIZED) win.corners(wp == SIZE_MAXIMIZED);
            if (ui) {
                ui->dismissPopups();
                ui->visible(wp != SIZE_MINIMIZED);
            }
            // DefWindowProc owns the message pump until a sizing drag ends.
            if (ui && win.sizing && wp != SIZE_MINIMIZED && !win.drawing)
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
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
            win.dirty = true;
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
            if (ui && wp == 2) { // task progress; only armed while an operation runs
                win.dirty = true;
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
            if (ui && !win.ime.IsComposing() && ui->key(keyPress(wp))) return 0;
            break;
        case WM_LBUTTONDBLCLK:
            win.dirty = true;
            if (ui && ui->mouse(pointer(msg), GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;
            msg = WM_LBUTTONDOWN;
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            win.dirty = true;
            if (ui && ui->mouse(pointer(msg), GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;
            break;
        case WM_MOUSEHWHEEL: // tilt wheels and touchpads; RmlUi's handler only knows the vertical one
            win.dirty = true;
            win.context->ProcessMouseWheel(
                Rml::Vector2f(static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA, 0.f),
                RmlWin32::GetKeyModifierState()
            );
            return 0;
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
        // The smoke test runs beside whatever the user has open.
        std::optional<nl::gui::InstanceLock> lock;
        if (!smoke) {
            lock.emplace(nl::gui::homeDirectory());
            if (!lock->held()) {
                lock->reveal();
                return 0;
            }
        }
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
        const int       width  = std::min<int>(MulDiv(1080, dpi, 96), work.right - work.left);
        const int       height = std::min<int>(MulDiv(700, dpi, 96), work.bottom - work.top);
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
        if (lock) lock->claim(w.handle);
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
        w.system.hwnd = w.handle;
        w.system.SetWindow(w.handle);
        // Edges are fine enough at high density that two samples do; four cost 60 MB more there.
        nlVulkanSamples = GetDpiForWindow(w.handle) >= 144 ? 2 : 4;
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
        auto font = [&](const char* name, const char* family, bool bold = false, bool fallback = false, int face = 0) {
            const auto path = std::filesystem::path(dir) / "Fonts" / name;
            return nl::gui::loadSystemFont(path, family, bold, fallback, face);
        };
        // One family for Latin and Chinese: face 1 of msyh*.ttc is "Microsoft YaHei UI", which has a real bold.
        const bool yahei = font("msyh.ttc", "ui", false, false, 1) && font("msyhbd.ttc", "ui", true, false, 1);
        if (!yahei) {
            font("segoeui.ttf", "ui");
            font("segoeuib.ttf", "ui", true);
        }
        font("consola.ttf", "code");
        if (!font("msyh.ttc", "chinese", false, true)) font("simsun.ttc", "chinese", false, true);
        font("seguisym.ttf", "symbol", false, true);
        RECT rect{};
        GetClientRect(w.handle, &rect);
        w.context = Rml::CreateContext("desktop", {rect.right, rect.bottom});
        if (!w.context) throw std::runtime_error("RmlUi context failed");
        auto* doc = w.context->LoadDocumentFromMemory(std::string(nl::embedded::desktopMarkup()), "desktop.rml");
        if (!doc) throw std::runtime_error("Cannot load desktop document");
        w.desktop = std::make_unique<Desktop>(w.host, *w.context, *doc, w.vk.preview, smoke);
        doc->Show();
        if (smoke) {
            DWORD corners = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(w.handle, 33, &corners, sizeof(corners)))) {
                w.system.trace << "DWM corner preference: " << corners << std::endl;
                if (corners != 2) throw std::runtime_error("Rounded corners not requested");
            }
            w.draw();
            checkFrame(w, *doc);
            {
                MINMAXINFO  limits{};
                MONITORINFO screen{sizeof(MONITORINFO)};
                SendMessageW(w.handle, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
                GetMonitorInfoW(MonitorFromWindow(w.handle, MONITOR_DEFAULTTONEAREST), &screen);
                if (limits.ptMaxSize.x != screen.rcWork.right - screen.rcWork.left
                    || limits.ptMaxSize.y > screen.rcWork.bottom - screen.rcWork.top)
                    throw std::runtime_error("Maximizing would cover the taskbar");
            }
            {
                auto*      button = doc->GetElementById("max");
                const auto at     = button->GetAbsoluteOffset(Rml::BoxArea::Border);
                POINT      p{
                    static_cast<LONG>(at.x + button->GetOffsetWidth() / 2),
                    static_cast<LONG>(at.y + button->GetOffsetHeight() / 2)
                };
                ClientToScreen(w.handle, &p);
                SendMessageW(w.handle, WM_NCMOUSEMOVE, HTMAXBUTTON, MAKELPARAM(p.x, p.y));
                w.draw();
                if (!button->IsPseudoClassSet("hover")) throw std::runtime_error("The maximize button does not light up");
                w.context->ProcessMouseLeave();
            }
            w.desktop->stress();
            w.draw();
            {
                auto task = doc->GetElementById("task");
                auto sync = doc->GetElementById("sync");
                w.desktop->beginTask("同步并重载", "正在上传并重载…");
                w.draw();
                if (task->IsClassSet("hidden") || !sync->IsClassSet("off"))
                    throw std::runtime_error("Running task is not visible");
                nl::gui::Reply reply;
                reply.command = "sync";
                reply.payload = {
                    {"data", {{"upload_files", 2}, {"remove_files", 0}, {"reload", {{"kind", "addons"}}}}}
                };
                w.desktop->result(std::move(reply));
                w.draw();
                if (w.desktop->taskRunning() || sync->IsClassSet("off") || !task->IsClassSet("done"))
                    throw std::runtime_error("Finished task did not restore the actions");
                auto results = doc->GetElementById("results");
                w.desktop->action("taskDetail");
                w.draw();
                if (results->IsClassSet("hidden")) throw std::runtime_error("Task detail did not open");
                w.desktop->action("taskDetail");
                w.draw();
                if (!results->IsClassSet("hidden")) throw std::runtime_error("Task detail did not close");
            }
            auto*      view   = doc->GetElementById("logView");
            const auto extent = view->GetScrollHeight() - view->GetClientHeight();
            if (extent < 2000000 || std::abs(view->GetScrollTop() - extent) > 1)
                throw std::runtime_error("Initial log tail not visible");
            view->SetScrollTop(extent / 2);
            w.draw();
            auto baseline = w.desktop->logBindings();
            auto count    = w.desktop->logViews();
            for (int i = 0; i < 60; ++i) {
                view->SetScrollTop(view->GetScrollTop() + std::round(22.f * GetDpiForWindow(w.handle) / 96));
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
            const auto first = doc->GetElementById("targetName")->GetInnerRML();
            click("env1");
            if (doc->GetElementById("mod0")) throw std::runtime_error("The other project kept the previous Mod paths");
            if (doc->GetElementById("targetName")->GetInnerRML() == first)
                throw std::runtime_error("The target project did not follow the selection");
            click("env0");
            if (!doc->GetElementById("mod0")) throw std::runtime_error("Project paths did not come back");
            click("new");
            static_cast<Rml::ElementFormControl*>(doc->GetElementById("newPath"))->SetValue("D:/ShopMod/behavior");
            w.desktop->action("addPath");
            w.draw();
            if (!doc->GetElementById("path0")) throw std::runtime_error("Add path interaction failed");
            click("cancel");
            const auto beforeTheme = w.rebuilds;
            click("theme");
            auto menuVisible = [&] { return !doc->GetElementById("popup")->IsClassSet("hidden"); };
            if (!menuVisible() || !doc->GetElementById("menuItem0")->IsClassSet("checked"))
                throw std::runtime_error("Theme menu did not show the system preference");
            click("menuItem1");
            if (menuVisible() || doc->IsClassSet("dark")) throw std::runtime_error("Light theme selection failed");
            click("theme");
            w.desktop->key({Key::End});
            w.desktop->key({Key::Enter});
            w.desktop->dispatch();
            w.draw();
            if (!doc->IsClassSet("dark") || menuVisible()) throw std::runtime_error("Dark theme selection failed");
            click("theme");
            w.desktop->key({Key::Escape});
            if (menuVisible()) throw std::runtime_error("Menu did not close on Escape");
            click("theme");
            click("menuItem0");
            if (w.rebuilds != beforeTheme) throw std::runtime_error("Theme change recreated the swapchain");
            click("devices");
            if (!menuVisible()) throw std::runtime_error("Device menu did not open");
            click("pageTitle");
            if (menuVisible()) throw std::runtime_error("Outside click did not close menu");
            click("moreActions");
            if (!menuVisible()) throw std::runtime_error("Actions menu failed");
            w.desktop->key({Key::Escape});
            auto run = [&](const char* id) {
                w.desktop->action(id);
                w.draw();
            };
            run("filterFocus");
            if (doc->GetElementById("filterBar")->IsClassSet("hidden")) throw std::runtime_error("Log search failed");
            click("clearFilter");
            if (!doc->GetElementById("filterBar")->IsClassSet("hidden"))
                throw std::runtime_error("Log search did not close");
            click("errors");
            if (view->GetScrollHeight() > extent / 2) throw std::runtime_error("Log error filter failed");
            click("level-all");
            click("logView");
            const auto selected = w.desktop->selectedText();
            if (selected.empty() || doc->GetElementById("detail")->IsClassSet("hidden")
                || !w.desktop->key({Key::Down}) || selected == w.desktop->selectedText())
                throw std::runtime_error("Log navigation failed");
            w.draw();
            click("closeDetail");
            w.desktop->action("latest");
            w.draw();
            click("launch");
            if (!menuVisible()) throw std::runtime_error("Missing device selection on offline launch");
            w.desktop->key({Key::Escape});
            {
                w.desktop->action("tab5");
                nl::gui::Reply list;
                list.command = "world";
                list.payload = nl::gui::Json::parse(R"({"data":{"action":"list","default_world":"netherlink_test","worlds":[
 {"id":"netherlink_test","name":"NetherLink","type":"flat","game_mode":"creative","configured":true,"created":true,"size_bytes":48234496,"last_played":1797900000000},
 {"id":"tmp_reward_fix","name":"tmp_reward_fix","type":"flat","game_mode":"creative","configured":true,"created":true,"size_bytes":31457280,"last_played":1796200000000,"behavior_packs":["a"]},
 {"id":"shop_dev","name":"商店联调","type":"infinite","game_mode":"survival","configured":true,"created":true,"in_use":true,"size_bytes":1288490188,"last_played":1797940000000},
 {"id":"tmp_ui_check","name":"tmp_ui_check","type":"flat","game_mode":"creative","configured":true,"created":false,"size_bytes":0},
 {"id":"my_castle","name":"我的城堡","configured":false,"created":true,"size_bytes":524288000,"last_played":1794400000000}
 ]}})");
                w.desktop->result(std::move(list));
                w.draw();
                click("world0");
                auto* remove = doc->GetElementById("worldsRemove");
                if (doc->GetElementById("world0")->IsClassSet("picked") || !remove->IsClassSet("off"))
                    throw std::runtime_error("The world in use can be deleted");
                w.desktop->action("worldsStale");
                w.draw();
                if (remove->IsClassSet("off")) throw std::runtime_error("Unused worlds were not picked");
            }
            {
                w.desktop->action("tab1");
                nl::gui::smoke::checkInspector(
                    *w.desktop,
                    *w.context,
                    *doc,
                    GetDpiForWindow(w.handle) / 96.f,
                    [&] { w.draw(); }
                );
            }
            nl::gui::smoke::checkPerf(
                *w.desktop, *w.context, *doc, GetDpiForWindow(w.handle) / 96.f, [&] { w.draw(); }
            );
            click("tab2");
            if (doc->GetElementById("page2")->IsClassSet("hidden")) throw std::runtime_error("Page selection failed");
            click("tab0");
            run("filterFocus");
            static_cast<Rml::ElementFormControl*>(doc->GetElementById("filter"))->SetValue("no matching rows");
            w.desktop->action("filter");
            w.draw();
            click("resetFilters");
            if (view->GetScrollHeight() < extent) throw std::runtime_error("Reset filters failed");
            SendMessageW(w.handle, WM_ENTERSIZEMOVE, 0, 0);
            for (int i = 0; i < 12; ++i) {
                auto previous = w.draws;
                SetWindowPos(
                    w.handle,
                    nullptr,
                    0,
                    0,
                    MulDiv(1150 - i * 12, dpi, 96),
                    MulDiv(740 - i * 6, dpi, 96),
                    SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
                );
                if (w.draws == previous) SendMessageW(w.handle, WM_PAINT, 0, 0);
                if (w.draws == previous) throw std::runtime_error("Sizing loop did not present");
            }
            SendMessageW(w.handle, WM_EXITSIZEMOVE, 0, 0);
            w.system.trace << "12 live resizes; no swapchain rebuilds during theme changes" << std::endl;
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
            // Finish any short hover transitions before checking the static frame.
            for (int i = 0; i < 20 && w.context->GetNextUpdateDelay() < 1.0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                w.draw();
            }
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
            // Never expose an uninitialized surface while WIC uploads the atlas
            // and FreeType builds the first set of glyphs.
            if (!w.draw() && !w.draw()) throw std::runtime_error("无法显示首帧，请检查 Vulkan 驱动");
            // A frame presented while the window is hidden can be dropped, leaving a black
            // rectangle. A cloaked window is composed like a visible one, so it appears complete.
            BOOL cloaked = TRUE;
            DwmSetWindowAttribute(w.handle, DWMWA_CLOAK, &cloaked, sizeof(cloaked));
            ShowWindow(w.handle, SW_SHOWNORMAL);
            w.paint();
            DwmFlush();
            cloaked = FALSE;
            DwmSetWindowAttribute(w.handle, DWMWA_CLOAK, &cloaked, sizeof(cloaked));
            w.dirty = true;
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

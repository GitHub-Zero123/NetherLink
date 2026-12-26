#include "window.hpp"
#include <dwmapi.h>
#include <windowsx.h>
#include <imm.h>
#include <cwchar>
#include <stdexcept>

namespace apk {
    namespace {
        constexpr wchar_t className[] = L"NetherLink.ApkHost.Window";
        constexpr UINT    updateTitle = WM_APP + 1, releaseWindow = WM_APP + 2, setGameplay = WM_APP + 3,
                          setEditing  = WM_APP + 4;
        constexpr DWORD   normalStyle = WS_OVERLAPPEDWINDOW | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;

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
    int  Window::keyCode(unsigned key) {
        if (key >= 'A' && key <= 'Z') return 29 + key - 'A';
        if (key >= '0' && key <= '9') return 7 + key - '0';
        if (key >= VK_F1 && key <= VK_F12) return 131 + key - VK_F1;
        switch (key) {
        case VK_ESCAPE:
            return 111;
        case VK_SPACE:
            return 62;
        case VK_RETURN:
            return 66;
        case VK_BACK:
            return 67;
        case VK_TAB:
            return 61;
        case VK_LEFT:
            return 21;
        case VK_RIGHT:
            return 22;
        case VK_UP:
            return 19;
        case VK_DOWN:
            return 20;
        case VK_SHIFT:
        case VK_LSHIFT:
            return 59;
        case VK_RSHIFT:
            return 60;
        case VK_CONTROL:
        case VK_LCONTROL:
            return 113;
        case VK_RCONTROL:
            return 114;
        case VK_DELETE:
            return 112;
        case VK_HOME:
            return 122;
        case VK_END:
            return 123;
        case VK_PRIOR:
            return 92;
        case VK_NEXT:
            return 93;
        case VK_OEM_1:
            return 74;
        case VK_OEM_2:
            return 76;
        case VK_OEM_3:
            return 68;
        case VK_OEM_4:
            return 71;
        case VK_OEM_5:
            return 73;
        case VK_OEM_6:
            return 72;
        case VK_OEM_7:
            return 75;
        case VK_OEM_PLUS:
            return 70;
        case VK_OEM_MINUS:
            return 69;
        case VK_OEM_PERIOD:
            return 56;
        case VK_OEM_COMMA:
            return 55;
        default:
            return 0;
        }
    }

    void Window::textInput(bool enabled) { PostMessageW(hwnd, setEditing, enabled, 0); }
    void Window::gameplay(bool active) { PostMessageW(hwnd, setGameplay, active, 0); }

    void Window::clip(HWND h) {
        RECT rect{};
        if (!GetClientRect(h, &rect) || IsRectEmpty(&rect) || GetForegroundWindow() != h) {
            releaseMouse(h);
            return;
        }
        rect = {content.left, content.top, content.left + content.drawWidth, content.top + content.drawHeight};
        MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&rect), 2);
        if (!ClipCursor(&rect)) releaseMouse(h);
    }
    void Window::grab(HWND h) {
        if (captured || !inGame || GetForegroundWindow() != h || GetFocus() != h) return;
        captured = true;
        clip(h);
        if (!captured) return;
        SetCursor(nullptr);
        if (!rawMouse) {
            RECT r{};
            GetClientRect(h, &r);
            POINT center{r.right / 2, r.bottom / 2};
            ClientToScreen(h, &center);
            SetCursorPos(center.x, center.y);
        }
    }
    void Window::releaseMouse(HWND) {
        resumeOnHud = false;
        if (captured) {
            captured = false;
            ClipCursor(nullptr);
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
        }
        eatClick = false;
        input.push({Input::release});
    }
    void Window::toggleFullscreen(HWND h) {
        if (!fullscreen) {
            MONITORINFO monitor{sizeof(MONITORINFO)};
            if (!GetWindowPlacement(h, &placement)
                || !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &monitor))
                return;
            fullscreen = true;
            SetWindowLongPtrW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
            auto& r = monitor.rcMonitor;
            SetWindowPos(
                h,
                HWND_TOP,
                r.left,
                r.top,
                r.right - r.left,
                r.bottom - r.top,
                SWP_FRAMECHANGED | SWP_NOACTIVATE
            );
        } else {
            fullscreen = false;
            SetWindowLongPtrW(h, GWL_STYLE, normalStyle | WS_VISIBLE);
            SetWindowPlacement(h, &placement);
            SetWindowPos(
                h,
                nullptr,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED
            );
        }
        if (captured) clip(h);
    }

    void Window::onInput(HWND h, UINT msg, WPARAM w, LPARAM l) {
        if (GetForegroundWindow() != h || GetFocus() != h) return;
        if (msg == WM_KEYDOWN || msg == WM_KEYUP) {
            const bool down = msg == WM_KEYDOWN;
            if (down && (l & (1ll << 30))) {
                if (!editing || (w != VK_BACK && w != VK_DELETE && w != VK_LEFT && w != VK_RIGHT)) return;
            }
            if (w == VK_ESCAPE && down && captured) releaseMouse(h);
            auto       scan     = int((l >> 16) & 0xff);
            const bool extended = (l & 0x01000000) != 0;
            if (w == VK_SHIFT && scan == 54) w = VK_RSHIFT;
            if (w == VK_CONTROL && extended) w = VK_RCONTROL;
            if (auto key = keyCode(unsigned(w))) {
                // Set 1 and Linux evdev coincide for the ordinary letter/number rows.
                if (extended) switch (w) {
                    case VK_LEFT:
                        scan = 105;
                        break;
                    case VK_RIGHT:
                        scan = 106;
                        break;
                    case VK_UP:
                        scan = 103;
                        break;
                    case VK_DOWN:
                        scan = 108;
                        break;
                    case VK_RCONTROL:
                        scan = 97;
                        break;
                    case VK_DELETE:
                        scan = 111;
                        break;
                    case VK_HOME:
                        scan = 102;
                        break;
                    case VK_END:
                        scan = 107;
                        break;
                    case VK_PRIOR:
                        scan = 104;
                        break;
                    case VK_NEXT:
                        scan = 109;
                        break;
                    }
                input.push({Input::key, key, scan, down});
            }
            return;
        }
        if (msg == WM_INPUT) {
            if (!captured || !rawMouse || GET_RAWINPUT_CODE_WPARAM(w) != RIM_INPUT) return;
            RAWINPUT data{};
            UINT     bytes = sizeof(data);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &data, &bytes, sizeof(RAWINPUTHEADER))
                    != sizeof(data)
                || data.header.dwType != RIM_TYPEMOUSE)
                return;
            auto& mouse = data.data.mouse;
            if (!(mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (mouse.lLastX || mouse.lLastY))
                input.push({Input::move, 0, 0, false, true, float(mouse.lLastX), float(mouse.lLastY)});
            return;
        }
        POINT pos{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (msg == WM_MOUSEWHEEL) ScreenToClient(h, &pos);
        Input e{Input::move, 0, 0, false, captured, float(pos.x), float(pos.y)};
        // Transform before queuing: a subsequent WM_SIZE must not move a
        // click already in flight. Always let an outstanding button go up.
        if (!captured && !content.pointer(e.x, e.y)
            && msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP)
            return;
        if (msg == WM_MOUSEMOVE) {
            if (captured) {
                if (rawMouse) return;
                RECT rect{};
                GetClientRect(h, &rect);
                POINT center{rect.right / 2, rect.bottom / 2};
                e.x -= center.x;
                e.y -= center.y;
                if (!e.x && !e.y) return;
                ClientToScreen(h, &center);
                SetCursorPos(center.x, center.y);
            } else if (inGame) return;
        } else if (msg == WM_MOUSEWHEEL) {
            e.kind   = Input::wheel;
            e.scroll = float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA;
        } else {
            if (msg == WM_LBUTTONDOWN && inGame && !captured) {
                grab(h);
                eatClick = captured;
                return;
            }
            if (msg == WM_LBUTTONUP && eatClick) {
                eatClick = false;
                return;
            }
            e.kind = Input::button;
            e.code = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 1
                   : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 2
                                                                    : 4;
            e.down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN;
        }
        if (captured && e.kind != Input::move) e.x = e.y = 0;
        input.push(e);
    }
    LRESULT CALLBACK Window::proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        if (msg == WM_NCCREATE) {
            auto info = reinterpret_cast<CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(info->lpCreateParams));
        }
        auto self = reinterpret_cast<Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        // The presentation child has no Window pointer. Its parent owns
        // focus, mouse input, caption and lifetime.
        if (!self) {
            if (msg == WM_NCHITTEST) return HTTRANSPARENT;
            return DefWindowProcW(h, msg, w, l);
        }
        switch (msg) {
        case setEditing:
            if (self->editing != bool(w)) {
                self->editing   = bool(w);
                self->composing = false;
                // Only associate the window's own input context while editing.
                // Otherwise a Chinese IME could consume WASD before it reaches the game.
                if (self->editing) ImmAssociateContextEx(h, nullptr, IACE_DEFAULT);
                else ImmAssociateContext(h, nullptr);
            }
            return 0;
        case WM_IME_STARTCOMPOSITION:
            self->composing = self->editing;
            break;
        case WM_IME_ENDCOMPOSITION:
            self->composing = false;
            break;
        case setGameplay:
            self->inGame = w != 0;
            if (!self->inGame && self->captured) {
                self->releaseMouse(h);
                self->resumeOnHud = true;
            } else if (self->inGame && self->resumeOnHud) {
                self->resumeOnHud = false;
                self->grab(h);
            }
            return 0;
        case WM_SETFOCUS:
            self->input.push({Input::focus, 1});
            break;
        case WM_KILLFOCUS:
            self->composing = false;
            self->releaseMouse(h);
            self->input.push({Input::focus, 0});
            break;
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE) self->releaseMouse(h);
            break;
        case WM_CANCELMODE:
        case WM_ENTERSIZEMOVE:
        case WM_ENTERMENULOOP:
            self->releaseMouse(h);
            break;
        case WM_SIZE:
            if (w == SIZE_MINIMIZED) {
                self->releaseMouse(h);
                break;
            }
            if (LOWORD(l) && HIWORD(l)) {
                auto& view = self->content;
                view.resize(LOWORD(l), HIWORD(l));
                if (self->surface) {
                    SetWindowPos(self->surface, nullptr, view.left, view.top, view.drawWidth, view.drawHeight,
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
                    InvalidateRect(h, nullptr, TRUE);
                }
                self->input.push({Input::resize, LOWORD(l), HIWORD(l)});
            }
            if (self->captured) self->clip(h);
            break;
        case WM_MOVE:
            if (self->captured) self->clip(h);
            break;
        case WM_GETMINMAXINFO: {
            auto info            = reinterpret_cast<MINMAXINFO*>(l);
            info->ptMinTrackSize = {480, 320};
            return 0;
        }
        case WM_DPICHANGED:
            if (!self->fullscreen) {
                auto r = reinterpret_cast<RECT*>(l);
                SetWindowPos(
                    h,
                    nullptr,
                    r->left,
                    r->top,
                    r->right - r->left,
                    r->bottom - r->top,
                    SWP_NOACTIVATE | SWP_NOZORDER
                );
            }
            return 0;
        case WM_SETCURSOR:
            if (self->captured && LOWORD(l) == HTCLIENT) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        case WM_INPUT:
            self->onInput(h, msg, w, l);
            break; // DefWindowProc releases the raw input packet.
        case WM_CHAR:
            // TranslateMessage and the IME deliver committed UTF-16 here.
            // Never collect characters in the background or during gameplay.
            if (self->editing && GetForegroundWindow() == h && GetFocus() == h && w >= 32 && w <= 0xffff && w != 127)
                self->input.push({Input::character, int(w)});
            return 0;
        case WM_KEYDOWN:
            if (self->composing) break; // Enter/Esc select or cancel the IME candidate first.
            // Host-only shortcut: never synthesize a game key for F11.
            if (w == VK_F11) {
                if (!(l & (1ll << 30))) self->toggleFullscreen(h);
                return 0;
            }
            [[fallthrough]];
        case WM_KEYUP:
            if (w == VK_F11) return 0;
            [[fallthrough]];
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MOUSEWHEEL:
        case WM_MOUSEMOVE:
            self->onInput(h, msg, w, l);
            return 0;
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            applyCaptionTheme(h);
            break;
        case WM_CLOSE:
            self->releaseMouse(h);
            self->closing = true;
            ShowWindow(h, SW_HIDE);
            return 0;
        case releaseWindow:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            self->releaseMouse(h);
            self->closing = true;
            PostQuitMessage(0);
            return 0;
        case updateTitle: {
            RECT area{};
            GetClientRect(h, &area);
            wchar_t title[160]{};
            swprintf_s(
                title,
                L"NetherLink  |  %ld x %ld  |  %s  |  %u.%u FPS  |  frame %u",
                area.right,
                area.bottom,
                self->editing    ? L"Editing text"
                : self->captured ? L"Esc: release mouse"
                : self->inGame   ? L"Click to capture"
                                 : L"F11: fullscreen",
                unsigned(l) / 10,
                unsigned(l) % 10,
                unsigned(w)
            );
            SetWindowTextW(h, title);
            return 0;
        }
        case WM_ERASEBKGND: {
            // WS_CLIPCHILDREN keeps this fill out of the EGL surface.
            RECT client{};
            GetClientRect(h, &client);
            FillRect(reinterpret_cast<HDC>(w), &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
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
        constexpr DWORD style = normalStyle;
        RECT            rect{0, 0, Presentation::canvasWidth, Presentation::canvasHeight};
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
                outer.right - outer.left + Presentation::canvasWidth - client.right,
                outer.bottom - outer.top + Presentation::canvasHeight - client.bottom,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
            );
            GetClientRect(h, &client);
            content.resize(client.right, client.bottom);
            surface = CreateWindowExW(
                WS_EX_NOPARENTNOTIFY, className, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS,
                content.left, content.top, content.drawWidth, content.drawHeight, h, nullptr, cls.hInstance, nullptr
            );
            if (!surface) {
                DestroyWindow(h);
                h = nullptr;
            }
        }
        if (h) {
            RAWINPUTDEVICE device{1, 2, 0, h};
            rawMouse = RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
            ImmAssociateContext(h, nullptr);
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
        if (rawMouse) {
            RAWINPUTDEVICE device{1, 2, RIDEV_REMOVE, nullptr};
            RegisterRawInputDevices(&device, 1, sizeof(device));
        }
        UnregisterClassW(className, cls.hInstance);
    }
} // namespace apk

// SDL3 + OpenGL 3.3 window host, used on macOS. It also builds on Windows
// (NETHERLINK_GUI_SDL=ON) so the portable code and the Mac layout can be checked there.
#include "desktop.hpp"
#include "smoke_tree.hpp"
#include "chrome_mac.hpp"
#include "single_instance.hpp"
#include "font_file.hpp"
#include "netherlink/common/file_tree.hpp"
#include <RmlUi_Platform_SDL.h>
#include <RmlUi_Renderer_GL3.h>
#include <RmlUi/Core.h>
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace nl::embedded {
    std::string_view desktopMarkup() noexcept;
    std::string_view desktopIcons() noexcept;
} // namespace nl::embedded

namespace {
    using nl::gui::Desktop;
    using nl::gui::Key;
    using nl::gui::KeyPress;
    using nl::gui::Pointer;
    using nl::gui::Timer;

    constexpr double kHeaderHeight = 56; // points; matches #header in desktop.rml

    std::runtime_error failure(const std::string& what) { return std::runtime_error(what + ": " + SDL_GetError()); }

    class SdlPlatform final : public nl::gui::Platform {
    public:
        SDL_Window* window = nullptr;
        Uint32      wakeEvent = 0;
        struct Schedule {
            Uint64 interval = 0, due = 0; // milliseconds; interval 0 means stopped
        };
        std::array<Schedule, 3> timers{};

        bool macStyle() const override { return true; }
        bool systemDark() override { return SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK; }
        bool animations() override { return !nl::gui::mac::reduceMotion(); }
        void frameDark(bool dark) override {
            nl::gui::mac::setAppearance(window, dark);
            nl::gui::mac::layoutTrafficLights(window, kHeaderHeight);
        }
        bool confirm(const std::string& question) override {
            const SDL_MessageBoxButtonData buttons[] = {
                {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "取消"},
                {0, 1, "继续"}
            };
            const SDL_MessageBoxData box{
                SDL_MESSAGEBOX_WARNING,
                window,
                "NetherLink",
                question.c_str(),
                2,
                buttons,
                nullptr
            };
            int chosen = 0;
            return SDL_ShowMessageBox(&box, &chosen) && chosen == 1;
        }
        std::vector<std::filesystem::path> pick(bool folders) override {
            // SDL dialogs are asynchronous; keep pumping events until the callback arrives.
            struct Selection {
                std::atomic<bool>                  done{false};
                std::vector<std::filesystem::path> paths;
                std::string                        error;
            } selection;
            const SDL_DialogFileCallback collect = [](void* data, const char* const* files, int) {
                auto& result = *static_cast<Selection*>(data);
                if (!files) result.error = SDL_GetError();
                else
                    for (; *files; ++files)
                        result.paths.emplace_back(reinterpret_cast<const char8_t*>(*files));
                result.done = true;
            };
            static const SDL_DialogFileFilter json{"MCDevTool (*.json)", "json"};
            if (folders) SDL_ShowOpenFolderDialog(collect, &selection, window, nullptr, true);
            else SDL_ShowOpenFileDialog(collect, &selection, window, &json, 1, nullptr, false);
            while (!selection.done) {
                SDL_PumpEvents();
                SDL_Delay(10);
            }
            if (!selection.error.empty()) throw std::runtime_error("无法打开文件选择器：" + selection.error);
            return selection.paths;
        }
        void openUrl(const std::string& url) override { SDL_OpenURL(url.c_str()); }
        void reveal(const std::filesystem::path& file) override {
            if (nl::gui::mac::reveal(nl::pathToUtf8(file).c_str())) return;
            // The preview build has no file selection; showing the folder is enough there.
            SDL_OpenURL(("file:///" + nl::pathToUtf8(file.parent_path())).c_str());
        }
        void minimize() override { SDL_MinimizeWindow(window); }
        void toggleMaximize() override {
            if (maximized()) SDL_RestoreWindow(window);
            else SDL_MaximizeWindow(window);
        }
        void close() override {
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
        }
        bool maximized() override { return (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0; }
        void startTimer(Timer timer, int milliseconds) override {
            timers[static_cast<int>(timer)] = {Uint64(milliseconds), SDL_GetTicks() + Uint64(milliseconds)};
        }
        void stopTimer(Timer timer) override { timers[static_cast<int>(timer)] = {}; }
        void capturePointer(bool capture) override { SDL_CaptureMouse(capture); }
        std::function<void()> waker() override {
            return [type = wakeEvent] {
                SDL_Event wake{};
                wake.type = type;
                SDL_PushEvent(&wake);
            };
        }
    };

    struct System final : SystemInterface_SDL {
        explicit System(SDL_Window* window)
        : SystemInterface_SDL(window),
          horizontal(SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE)) {}
        ~System() override { SDL_DestroyCursor(horizontal); }
        void SetMouseCursor(const Rml::String& name) override {
            if (name == "resize-horizontal") SDL_SetCursor(horizontal);
            else SystemInterface_SDL::SetMouseCursor(name);
        }
        bool LogMessage(Rml::Log::Type level, const Rml::String& message) override {
            SDL_Log("%s", message.c_str());
            if (trace && level <= Rml::Log::LT_WARNING) trace << message << std::endl;
            return true;
        }
        SDL_Cursor*   horizontal;
        std::ofstream trace;
    };

    struct Renderer final : RenderInterface_GL3 {
        nl::gui::Preview   preview;
        Rml::TextureHandle LoadTexture(Rml::Vector2i& size, const Rml::String& source) override {
            nl::gui::Preview        icons;
            const nl::gui::Preview* image = nullptr;
            if (source == "?icons") {
                icons = nl::gui::decodeIcons(nl::embedded::desktopIcons());
                image = &icons;
            } else if (source == "?device") image = &preview;
            if (!image || image->rgba.empty()) return {};
            size = {image->width, image->height};
            return GenerateTexture({image->rgba.data(), image->rgba.size()}, size);
        }
    };

    void loadFonts() {
        auto font = [](const char* path, const char* family, bool bold, bool fallback, int face) {
            return nl::gui::loadSystemFont(path, family, bold, fallback, face);
        };
#ifdef __APPLE__
        // Hiragino covers Latin and Chinese with a real bold. PingFang is avoided: newer systems
        // ship it in a variable format that FreeType may not read.
        const char* sans = "/System/Library/Fonts/Hiragino Sans GB.ttc";
        if (!font(sans, "ui", false, false, 0) || !font(sans, "ui", true, false, 2)) {
            font("/System/Library/Fonts/STHeiti Light.ttc", "ui", false, false, 1);
            font("/System/Library/Fonts/STHeiti Medium.ttc", "ui", true, false, 1);
        }
        font("/System/Library/Fonts/Menlo.ttc", "code", false, false, 0);
        if (!font(sans, "chinese", false, true, 0))
            font("/System/Library/Fonts/STHeiti Light.ttc", "chinese", false, true, 1);
        font("/System/Library/Fonts/Apple Symbols.ttf", "symbol", false, true, 0);
#else
        font("C:/Windows/Fonts/msyh.ttc", "ui", false, false, 1);
        font("C:/Windows/Fonts/msyhbd.ttc", "ui", true, false, 1);
        font("C:/Windows/Fonts/consola.ttf", "code", false, false, 0);
        font("C:/Windows/Fonts/msyh.ttc", "chinese", false, true, 0);
        font("C:/Windows/Fonts/seguisym.ttf", "symbol", false, true, 0);
#endif
    }

    Key translate(SDL_Keycode code) {
        switch (code) {
        case SDLK_ESCAPE: return Key::Escape;
        case SDLK_RETURN:
        case SDLK_KP_ENTER: return Key::Enter;
        case SDLK_SPACE: return Key::Space;
        case SDLK_TAB: return Key::Tab;
        case SDLK_UP: return Key::Up;
        case SDLK_DOWN: return Key::Down;
        case SDLK_LEFT: return Key::Left;
        case SDLK_RIGHT: return Key::Right;
        case SDLK_HOME: return Key::Home;
        case SDLK_END: return Key::End;
        case SDLK_F4: return Key::F4;
        case SDLK_F5: return Key::F5;
        case SDLK_C: return Key::C;
        case SDLK_D: return Key::D;
        case SDLK_F: return Key::F;
        case SDLK_K: return Key::K;
        case SDLK_N: return Key::N;
        case SDLK_R: return Key::R;
        default:
            if (code >= SDLK_1 && code <= SDLK_6)
                return static_cast<Key>(static_cast<int>(Key::Digit1) + static_cast<int>(code - SDLK_1));
            return Key::None;
        }
    }

#ifdef __APPLE__
    constexpr SDL_Keymod kCommand = SDL_KMOD_GUI;
#else
    constexpr SDL_Keymod kCommand = SDL_KMOD_CTRL;
#endif

    struct App {
        SdlPlatform                 platform;
        SDL_Window*                 window  = nullptr;
        SDL_GLContext               gl      = nullptr;
        std::unique_ptr<System>     system;
        std::unique_ptr<Renderer>   renderer;
        TextInputMethodEditor_SDL   ime;
        Rml::Context*               context = nullptr;
        Rml::ElementDocument*       document = nullptr;
        std::unique_ptr<Desktop>    desktop;
        Rml::Vector2i               viewport{};
        float                       scale   = 0; // pixels per dp
        double                      next    = INFINITY;
        bool                        running = true, dirty = true, drawing = false, composing = false;
        std::string                 capture; // write the next frame to this BMP file

        float density() const { return SDL_GetWindowPixelDensity(window); }

        void draw() {
            int width = 0, height = 0;
            SDL_GetWindowSizeInPixels(window, &width, &height);
            if (width <= 0 || height <= 0) return;
            if (viewport != Rml::Vector2i{width, height}) {
                viewport = {width, height};
                renderer->SetViewport(width, height);
                context->SetDimensions(viewport);
            }
            const float current = SDL_GetWindowDisplayScale(window);
            if (current != scale) {
                scale = current;
                context->SetDensityIndependentPixelRatio(scale);
            }
            desktop->update(scale);
            renderer->Clear();
            renderer->BeginFrame();
            context->Render();
            renderer->EndFrame();
            if (!capture.empty()) save(width, height);
            SDL_GL_SwapWindow(window);
        }
        void save(int width, int height) {
            using ReadPixels = void(
#ifdef _WIN32
                __stdcall
#endif
                    *)(int, int, int, int, unsigned, unsigned, void*);
            const auto read = reinterpret_cast<ReadPixels>(SDL_GL_GetProcAddress("glReadPixels"));
            std::vector<std::uint8_t> pixels(std::size_t(width) * height * 4);
            if (read) read(0, 0, width, height, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, pixels.data());
            SDL_Surface* surface =
                SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32, pixels.data(), width * 4);
            if (surface) {
                SDL_FlipSurface(surface, SDL_FLIP_VERTICAL);
                SDL_SetSurfaceBlendMode(surface, SDL_BLENDMODE_NONE);
                SDL_Surface* opaque = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_BGR24);
                if (opaque) SDL_SaveBMP(opaque, capture.c_str());
                SDL_DestroySurface(opaque);
                SDL_DestroySurface(surface);
            }
            capture.clear();
        }
        void paint() {
            if (drawing || !desktop || (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)) return;
            drawing             = true;
            dirty               = false;
            const double start  = system->GetElapsedTime();
            draw();
            next    = std::max(start + 1.0 / 120, system->GetElapsedTime() + context->GetNextUpdateDelay());
            drawing = false;
        }

        void key(const SDL_KeyboardEvent& event) {
            KeyPress press;
            press.key     = translate(event.key);
            press.command = (event.mod & kCommand) != 0;
            press.control = (event.mod & SDL_KMOD_CTRL) != 0;
            press.alt     = (event.mod & SDL_KMOD_ALT) != 0;
            press.shift   = (event.mod & SDL_KMOD_SHIFT) != 0;
            if (composing || desktop->key(press)) return;
            // RmlUi's text widgets know Ctrl for copy, paste and selection; map Command onto it.
            int modifiers = 0;
            if (press.command || press.control) modifiers |= Rml::Input::KM_CTRL;
            if (press.shift) modifiers |= Rml::Input::KM_SHIFT;
            if (press.alt) modifiers |= Rml::Input::KM_ALT;
            context->ProcessKeyDown(RmlSDL::ConvertKey(int(event.key)), modifiers);
            if (press.key == Key::Enter && !press.command) context->ProcessTextInput('\n');
        }
        // Drags of the divider, the sidebar header and environments are handled before RmlUi.
        bool pointer(Pointer kind, float x, float y) {
            return desktop->mouse(kind, int(x * density()), int(y * density()));
        }

        void handle(SDL_Event& event) {
            dirty = true;
            if (event.type == platform.wakeEvent) {
                desktop->receive();
                return;
            }
            switch (event.type) {
            case SDL_EVENT_QUIT: running = false; return;
            case SDL_EVENT_KEY_DOWN: key(event.key); return;
            case SDL_EVENT_TEXT_EDITING:
                composing = event.edit.text && *event.edit.text;
                ime.HandleEdit(event.edit);
                return;
            case SDL_EVENT_TEXT_INPUT: composing = false; break;
            case SDL_EVENT_MOUSE_MOTION:
                if (pointer(Pointer::Move, event.motion.x, event.motion.y)) return;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (event.button.button != SDL_BUTTON_LEFT) break;
                if (event.button.clicks == 2 && pointer(Pointer::DoubleClick, event.button.x, event.button.y)) return;
                if (pointer(Pointer::Down, event.button.x, event.button.y)) return;
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (event.button.button == SDL_BUTTON_LEFT && pointer(Pointer::Up, event.button.x, event.button.y))
                    return;
                break;
            case SDL_EVENT_SYSTEM_THEME_CHANGED: desktop->theme(); return;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                desktop->dismissPopups();
                desktop->cancelDrag();
                return;
            case SDL_EVENT_WINDOW_MINIMIZED: desktop->visible(false); return;
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
                desktop->visible(true);
                nl::gui::mac::layoutTrafficLights(window, kHeaderHeight);
                return;
            case SDL_EVENT_WINDOW_RESIZED:
                desktop->dismissPopups();
                nl::gui::mac::layoutTrafficLights(window, kHeaderHeight);
                return;
            case SDL_EVENT_WINDOW_FOCUS_GAINED: nl::gui::mac::layoutTrafficLights(window, kHeaderHeight); return;
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: document->SetClass("fullscreen", true); return;
            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
                document->SetClass("fullscreen", false);
                nl::gui::mac::layoutTrafficLights(window, kHeaderHeight);
                return;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: return; // draw() reads both
            case SDL_EVENT_MOUSE_WHEEL:
                // RmlUi's handler drops the sideways part of a touchpad swipe.
                if (event.wheel.x != 0) {
                    context->ProcessMouseWheel(Rml::Vector2f(event.wheel.x, -event.wheel.y), RmlSDL::GetKeyModifierState());
                    return;
                }
                break;
            default: break;
            }
            RmlSDL::InputEventHandler(context, window, event);
        }

        void loop() {
            while (running) {
                SDL_Event event;
                while (running && SDL_PollEvent(&event)) {
                    handle(event);
                    desktop->dispatch();
                }
                if (!running) break;
                const Uint64 now = SDL_GetTicks();
                auto&        live = platform.timers[static_cast<int>(Timer::Live)];
                if (live.interval && now >= live.due) {
                    live.due = now + live.interval;
                    desktop->tick();
                    dirty = true;
                }
                auto& progress = platform.timers[static_cast<int>(Timer::Progress)];
                if (progress.interval && now >= progress.due) {
                    progress.due = now + progress.interval;
                    dirty        = true;
                }
                if (dirty || system->GetElapsedTime() >= next) paint();
                if (dirty) continue;
                // Sleep until input, a bridge delivery, an animation frame or a timer.
                Sint64 wait = -1;
                auto   until = [&](double milliseconds) {
                    const auto value = static_cast<Sint64>(std::clamp(std::ceil(milliseconds), 0.0, 3600000.0));
                    wait             = wait < 0 ? value : std::min(wait, value);
                };
                if (std::isfinite(next)) until((next - system->GetElapsedTime()) * 1000);
                for (const auto& timer : platform.timers)
                    if (timer.interval) until(double(timer.due) - double(SDL_GetTicks()));
                SDL_WaitEventTimeout(nullptr, static_cast<Sint32>(wait));
            }
        }

        static SDL_HitTestResult SDLCALL hitTest(SDL_Window* window, const SDL_Point* point, void* data) {
            auto& app = *static_cast<App*>(data);
            if (!app.desktop) return SDL_HITTEST_NORMAL;
            const float density = app.density();
            const auto  hit     = app.desktop->hit(int(point->x * density), int(point->y * density));
            if (hit != nl::gui::Hit::Caption) return SDL_HITTEST_NORMAL;
            return nl::gui::mac::titleDoubleClick(window) ? SDL_HITTEST_NORMAL : SDL_HITTEST_DRAGGABLE;
        }
        // macOS runs its own loop during a live resize; repaint from the event watch.
        static bool SDLCALL watch(void* data, SDL_Event* event) {
            if (event->type == SDL_EVENT_WINDOW_EXPOSED) static_cast<App*>(data)->paint();
            return true;
        }

        void open(bool smoke) {
            SDL_SetHint(SDL_HINT_IME_IMPLEMENTED_UI, "composition");
            SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
            if (!SDL_Init(SDL_INIT_VIDEO)) throw failure("无法初始化窗口系统");
            platform.wakeEvent = SDL_RegisterEvents(1);

            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG); // required by macOS
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

            // Sizes are in dp; convert to the window system's units (points on macOS).
#ifdef __APPLE__
            const float units = 1;
#else
            const float units = std::max(1.f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
#endif
            int      width = int(1080 * units), height = int(700 * units);
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable)) {
                width  = std::min(width, usable.w);
                height = std::min(height, usable.h);
            }
            window = SDL_CreateWindow(
                "NetherLink",
                width,
                height,
                SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN
            );
            if (!window) throw failure("无法创建窗口");
            platform.window = window;
            SDL_SetWindowMinimumSize(window, int(960 * units), int(560 * units));
            nl::gui::mac::adoptWindow(window);
            gl = SDL_GL_CreateContext(window);
            if (!gl || !SDL_GL_MakeCurrent(window, gl)) throw failure("无法创建 OpenGL 3.3 上下文");
            SDL_GL_SetSwapInterval(1);
            Rml::String detail;
            if (!RmlGL3::Initialize(&detail)) throw std::runtime_error("OpenGL 初始化失败：" + detail);

            system   = std::make_unique<System>(window);
            renderer = std::make_unique<Renderer>();
            if (!*renderer) throw std::runtime_error("OpenGL 渲染器初始化失败");
            if (smoke) system->trace.open("gui-smoke.log");
            Rml::SetSystemInterface(system.get());
            Rml::SetRenderInterface(renderer.get());
            Rml::SetTextInputHandler(&ime);
            if (!Rml::Initialise()) throw std::runtime_error("RmlUi 初始化失败");
            loadFonts();
            int pixels = 0, lines = 0;
            SDL_GetWindowSizeInPixels(window, &pixels, &lines);
            context = Rml::CreateContext("desktop", {pixels, lines});
            if (!context) throw std::runtime_error("RmlUi context failed");
            document = context->LoadDocumentFromMemory(std::string(nl::embedded::desktopMarkup()), "desktop.rml");
            if (!document) throw std::runtime_error("Cannot load desktop document");
            desktop = std::make_unique<Desktop>(platform, *context, *document, renderer->preview, smoke);
            document->Show();
            SDL_SetWindowHitTest(window, hitTest, this);
            SDL_AddEventWatch(watch, this);
        }

        void close() {
            SDL_RemoveEventWatch(watch, this);
            desktop.reset();
            if (context) {
                Rml::Shutdown();
                context = nullptr;
            }
            Rml::SetTextInputHandler(nullptr);
            renderer.reset();
            system.reset();
            if (gl) {
                RmlGL3::Shutdown();
                SDL_GL_DestroyContext(gl);
            }
            if (window) SDL_DestroyWindow(window);
            SDL_Quit();
        }

        // Drives the demo workspace without a device. With a directory, also saves screenshots,
        // which is the only way to look at the Mac build from a machine that is not a Mac.
        void smoke(const std::string& shots) {
            auto frame = [&] {
                SDL_PumpEvents();
                draw();
            };
            auto shoot = [&](const char* name) {
                frame();
                if (shots.empty()) return;
                capture = shots + "/" + name + ".bmp";
                draw();
            };
            auto require = [](bool condition, const char* what) {
                if (!condition) throw std::runtime_error(what);
            };
            auto element = [&](const char* id) {
                auto* found = document->GetElementById(id);
                require(found != nullptr, id);
                return found;
            };
            auto click = [&](const char* id) {
                auto*      button = element(id);
                const auto at     = button->GetAbsoluteOffset(Rml::BoxArea::Border);
                context->ProcessMouseMove(
                    int(at.x + button->GetOffsetWidth() / 2),
                    int(at.y + button->GetOffsetHeight() / 2),
                    0
                );
                context->ProcessMouseButtonDown(0, 0);
                context->ProcessMouseButtonUp(0, 0);
                desktop->dispatch();
                frame();
            };
            SDL_ShowWindow(window);
            frame();
            shoot("empty");
            require(!element("winButtons")->IsVisible(true), "Windows caption buttons are visible");
            {
                auto*      search = element("searchBox");
                const auto at     = search->GetAbsoluteOffset(Rml::BoxArea::Border);
                require(
                    std::abs(at.x + search->GetOffsetWidth() / 2 - viewport.x / 2.f) <= 5 * scale,
                    "Header search is not centered"
                );
                require(desktop->hit(int(at.x - 20 * scale), int(26 * scale)) == nl::gui::Hit::Caption, "No drag area");
                require(desktop->hit(int(at.x + 20), int(26 * scale)) == nl::gui::Hit::Client, "Search is draggable");
            }
            desktop->stress();
            frame();
            shoot("logs");
            auto* view = element("logView");
            require(view->GetScrollHeight() - view->GetClientHeight() > 2000000, "Log list is not virtualized");
            for (int tab : {1, 2, 3, 4, 0}) {
                desktop->action("tab" + std::to_string(tab));
                frame();
                if (tab == 1) {
                    nl::gui::smoke::checkInspector(*desktop, *context, *document, scale, [&] { frame(); });
                    shoot("inspector");
                }
                if (tab == 2) shoot("code");
                if (tab == 3) {
                    nl::gui::smoke::checkPerf(*desktop, *context, *document, scale, [&] { frame(); });
                    shoot("perf");
                }
            }
            {
                // The worlds page, filled by a reply as the phone would send it.
                desktop->action("tab5");
                nl::gui::Reply list;
                list.command = "world";
                list.payload = nl::gui::Json::parse(R"({"data":{"action":"list","default_world":"netherlink_test","worlds":[
 {"id":"netherlink_test","name":"NetherLink","type":"flat","game_mode":"creative","configured":true,"created":true,"size_bytes":48234496,"last_played":1797900000000},
 {"id":"tmp_reward_fix","name":"tmp_reward_fix","type":"flat","game_mode":"creative","configured":true,"created":true,"size_bytes":31457280,"last_played":1796200000000,"behavior_packs":["a"]},
 {"id":"shop_dev","name":"商店联调","type":"infinite","game_mode":"survival","configured":true,"created":true,"in_use":true,"size_bytes":1288490188,"last_played":1797940000000},
 {"id":"tmp_ui_check","name":"tmp_ui_check","type":"flat","game_mode":"creative","configured":true,"created":false,"size_bytes":0},
 {"id":"my_castle","name":"我的城堡","configured":false,"created":true,"size_bytes":524288000,"last_played":1794400000000}
 ]}})");
                desktop->result(std::move(list));
                frame();
                click("world0");
                require(!element("world0")->IsClassSet("picked"), "The world in use can be deleted");
                require(element("worldsRemove")->IsClassSet("off"), "Delete is offered with nothing picked");
                desktop->action("worldsStale");
                frame();
                require(!element("worldsRemove")->IsClassSet("off"), "Unused worlds were not picked");
                shoot("worlds");
                click("tab0");
            }
            {
                // Walk up to the nearest error card and look at it in the record panel.
                click("logView");
                for (int i = 0; i < 60 && desktop->selectedText().find("AssertionError") == std::string::npos; ++i) {
                    desktop->key({Key::Up});
                    frame();
                }
                require(desktop->selectedText().find("AssertionError") != std::string::npos, "Log navigation failed");
                require(!element("detail")->IsClassSet("hidden"), "Record panel did not open");
                shoot("detail");
                click("closeDetail");
                desktop->action("latest");
                frame();
            }
            require(
                element("env0")->GetChild(0)->GetChild(1)->GetClientWidth() > 20 * scale,
                "The project row lost its save id"
            );
            // Switching project swaps its Mod paths with it.
            click("env1");
            require(document->GetElementById("mod0") == nullptr, "The other project kept the previous Mod paths");
            shoot("switched");
            click("env0");
            require(document->GetElementById("mod0") != nullptr, "Project paths did not come back");
            click("new");
            static_cast<Rml::ElementFormControl*>(element("newPath"))->SetValue("D:/ShopMod/behavior");
            desktop->action("addPath");
            frame();
            shoot("dialog");
            require(document->GetElementById("path0") != nullptr, "Add path interaction failed");
            click("cancel");
            click("theme");
            require(!element("popup")->IsClassSet("hidden"), "Theme menu did not open");
            desktop->key({Key::Escape});
            require(element("popup")->IsClassSet("hidden"), "Menu did not close on Escape");
            desktop->action("theme:light");
            shoot("light");
            desktop->action("theme:dark");
            desktop->beginTask("同步并重载", "正在上传并重载…");
            frame();
            require(element("sync")->IsClassSet("off"), "Running task is not visible");
            nl::gui::Reply reply;
            reply.command = "sync";
            reply.payload = nl::gui::Json::parse(
                R"({"data":{"upload_files":2,"remove_files":0,"reload":{"kind":"addons"}}})"
            );
            desktop->result(std::move(reply));
            frame();
            require(!desktop->taskRunning() && !element("sync")->IsClassSet("off"), "Task did not finish");
            shoot("task");
            system->trace << "SDL smoke passed at " << viewport.x << " x " << viewport.y << ", scale " << scale
                          << std::endl;
        }
    };
} // namespace

int main(int argc, char** argv) {
    const bool        smoke = argc > 1 && std::strcmp(argv[1], "--smoke") == 0;
    const std::string shots = smoke && argc > 2 ? argv[2] : "";
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // WIC screenshot decoding in the preview build
#endif
    int  result = 0;
    // The smoke test runs beside whatever the user has open.
    std::optional<nl::gui::InstanceLock> lock;
    if (!smoke) {
        lock.emplace(nl::gui::homeDirectory());
        if (!lock->held()) {
            if (!lock->reveal()) nl::gui::mac::activate(lock->owner());
            return 0;
        }
    }
    auto app = std::make_unique<App>();
    try {
        app->open(smoke);
#ifdef _WIN32
        if (lock)
            lock->claim(SDL_GetPointerProperty(
                SDL_GetWindowProperties(app->window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr
            ));
#endif
        if (smoke) app->smoke(shots);
        else {
            app->draw(); // never show an uninitialized surface
            SDL_ShowWindow(app->window);
            nl::gui::mac::layoutTrafficLights(app->window, kHeaderHeight);
            app->loop();
        }
    } catch (const std::exception& e) {
        result = 1;
        std::fprintf(stderr, "%s\n", e.what());
        if (smoke) std::ofstream("gui-smoke.log", std::ios::app) << e.what() << '\n';
        else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NetherLink", e.what(), app->window);
    }
    app->close();
#ifdef _WIN32
    CoUninitialize();
#endif
    return result;
}

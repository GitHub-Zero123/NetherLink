// Browser host for the workbench: a canvas, WebGL 2 and the page script in www/app.js.
#include "desktop.hpp"
#include "host.hpp"
#include "netherlink/common/file_tree.hpp"
#include <RmlUi/Core.h>
#include <RmlUi_Renderer_GL3.h>
#include <emscripten.h>
#include <emscripten/html5.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>

namespace nl::embedded {
    std::string_view desktopMarkup() noexcept;
} // namespace nl::embedded

// clang-format off
EM_JS(void, js_run, (const char* args, const char* device), { Module.host.run(UTF8ToString(args), UTF8ToString(device)); });
EM_JS(void, js_save, (const char* json), { Module.host.save(UTF8ToString(json)); });
EM_JS(int, js_confirm, (const char* text), { return Module.host.confirm(UTF8ToString(text)) ? 1 : 0; });
EM_JS(void, js_pick, (int folders), { Module.host.pick(!!folders); });
EM_JS(void, js_open, (const char* url), { Module.host.open(UTF8ToString(url)); });
EM_JS(void, js_fullscreen, (), { Module.host.fullscreen(); });
EM_JS(void, js_sign_out, (), { Module.host.signOut(); });
EM_JS(void, js_copy, (const char* text), { Module.host.copy(UTF8ToString(text)); });
EM_JS(void, js_cursor, (const char* name), { Module.host.cursor(UTF8ToString(name)); });
EM_JS(void, js_input, (float x, float y, float height), { Module.host.input(x, y, height); });
EM_JS(void, js_error, (const char* text), { Module.host.error(UTF8ToString(text)); });
EM_JS(int, js_dark, (), { return matchMedia("(prefers-color-scheme: dark)").matches ? 1 : 0; });
EM_JS(int, js_motion, (), { return matchMedia("(prefers-reduced-motion: reduce)").matches ? 0 : 1; });
EM_JS(int, js_is_fullscreen, (), { return document.fullscreenElement ? 1 : 0; });
// clang-format on

namespace nl::web {
    void run(const std::string& args, const std::string& device) { js_run(args.c_str(), device.c_str()); }
    void saveWorkspace(const std::string& json) { js_save(json.c_str()); }
    bool confirm(const std::string& question) { return js_confirm(question.c_str()) != 0; }
    void pick(bool folders) { js_pick(folders); }
    void openUrl(const std::string& url) { js_open(url.c_str()); }
    void toggleFullscreen() { js_fullscreen(); }
    void signOut() { js_sign_out(); }
    void copy(const std::string& text) { js_copy(text.c_str()); }
    void cursor(const char* css) { js_cursor(css); }
    void showInput(float x, float y, float height) { js_input(x, y, height); }
    void hideInput() { js_input(0, 0, 0); }
} // namespace nl::web

namespace {
    using nl::gui::Desktop;
    using nl::gui::Json;
    using nl::gui::Key;
    using nl::gui::KeyPress;
    using nl::gui::Pointer;
    using nl::gui::Timer;

    double now() { return emscripten_get_now(); } // milliseconds

    class WebPlatform final : public nl::gui::Platform {
    public:
        struct Schedule {
            double interval = 0, due = 0; // interval 0 means stopped
        };
        std::array<Schedule, 3>            timers{};
        std::vector<std::filesystem::path> picked;
        std::function<void()>              wake;

        bool macStyle() const override { return false; }
        bool systemDark() override { return js_dark() != 0; }
        bool animations() override { return js_motion() != 0; }
        void frameDark(bool) override {}
        bool confirm(const std::string& question) override { return nl::web::confirm(question); }
        // The page's folder dialog cannot block. It opens on the first call, which returns nothing,
        // and nl_picked() repeats the action with the paths that were chosen on the server.
        std::vector<std::filesystem::path> pick(bool folders) override {
            if (picked.empty()) nl::web::pick(folders);
            return std::exchange(picked, {});
        }
        void openUrl(const std::string& url) override { nl::web::openUrl(url); }
        void reveal(const std::filesystem::path&) override {}
        void minimize() override {}
        void toggleMaximize() override { nl::web::toggleFullscreen(); }
        void close() override { nl::web::signOut(); }
        bool maximized() override { return js_is_fullscreen() != 0; }
        void startTimer(Timer timer, int milliseconds) override {
            timers[static_cast<int>(timer)] = {double(milliseconds), now() + milliseconds};
        }
        void stopTimer(Timer timer) override { timers[static_cast<int>(timer)] = {}; }
        void capturePointer(bool) override {} // the page captures every pressed pointer
        std::function<void()> waker() override { return wake; }
    };

    struct System final : Rml::SystemInterface {
        std::string clipboard;
        double      GetElapsedTime() override { return now() / 1000; }
        bool        LogMessage(Rml::Log::Type type, const Rml::String& message) override {
            emscripten_log(type <= Rml::Log::LT_WARNING ? EM_LOG_WARN : EM_LOG_CONSOLE, "%s", message.c_str());
            return true;
        }
        void SetMouseCursor(const Rml::String& name) override {
            static const std::map<std::string, const char*> names{
                {"pointer", "pointer"}, {"text", "text"},           {"move", "move"},
                {"cross", "crosshair"}, {"unavailable", "not-allowed"}, {"resize-horizontal", "ew-resize"},
                {"resize", "nwse-resize"}
            };
            const auto found = names.find(name);
            nl::web::cursor(found == names.end() ? "default" : found->second);
        }
        void SetClipboardText(const Rml::String& text) override {
            clipboard = text;
            nl::web::copy(text);
        }
        void GetClipboardText(Rml::String& text) override { text = clipboard; }
        void ActivateKeyboard(Rml::Vector2f caret, float height) override {
            nl::web::showInput(caret.x, caret.y, std::max(1.f, height));
        }
        void DeactivateKeyboard() override { nl::web::hideInput(); }
    };

    struct Renderer final : RenderInterface_GL3 {
        nl::gui::Preview   preview, icons;
        Rml::TextureHandle LoadTexture(Rml::Vector2i& size, const Rml::String& source) override {
            const nl::gui::Preview* image = source == "?icons" ? &icons : source == "?device" ? &preview : nullptr;
            if (!image || image->rgba.empty()) return {};
            size = {image->width, image->height};
            return GenerateTexture({image->rgba.data(), image->rgba.size()}, size);
        }
    };

    // Straight-alpha pixels from a 2D canvas; the renderer blends premultiplied ones.
    nl::gui::Preview premultiply(const std::uint8_t* pixels, int width, int height) {
        nl::gui::Preview image;
        if (!pixels || width <= 0 || height <= 0 || width > 2048 || height > 2048) return image;
        image.width  = width;
        image.height = height;
        image.rgba.assign(pixels, pixels + std::size_t(width) * height * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4)
            for (int c = 0; c < 3; ++c)
                image.rgba[i + c] = std::uint8_t((image.rgba[i + c] * image.rgba[i + 3] + 127) / 255);
        return image;
    }

    struct App {
        WebPlatform               platform;
        System                    system;
        std::unique_ptr<Renderer> renderer;
        Rml::Context*             context  = nullptr;
        Rml::ElementDocument*     document = nullptr;
        std::unique_ptr<Desktop>  desktop;
        Rml::Vector2i             size{};
        float                     ratio = 1;
        double                    next  = INFINITY; // seconds
        bool                      dirty = true, resized = true, visible = true;
        std::string               stored; // the project file as the server has it

        std::string projects() const {
            std::ifstream in(nl::gui::homeDirectory() / "environments.json", std::ios::binary);
            return {std::istreambuf_iterator<char>(in), {}};
        }
        // After input or a delivery: run queued actions and pass on a changed project file.
        void settle() {
            dirty = true;
            if (!desktop) return;
            desktop->dispatch();
            if (auto text = projects(); text != stored) {
                stored = std::move(text);
                nl::web::saveWorkspace(stored);
            }
        }
        void draw() {
            if (size.x <= 0 || size.y <= 0) return;
            if (std::exchange(resized, false)) {
                renderer->SetViewport(size.x, size.y);
                context->SetDimensions(size);
                context->SetDensityIndependentPixelRatio(ratio);
            }
            desktop->update(ratio);
            renderer->Clear();
            renderer->BeginFrame();
            context->Render();
            renderer->EndFrame();
        }
        // Returns the milliseconds until the next frame is due, or -1 when only input can change anything.
        double frame() {
            const auto time = now();
            auto&      live = platform.timers[static_cast<int>(Timer::Live)];
            if (live.interval > 0 && time >= live.due) {
                live.due = time + live.interval;
                desktop->tick();
                settle();
            }
            auto& progress = platform.timers[static_cast<int>(Timer::Progress)];
            if (progress.interval > 0 && time >= progress.due) {
                progress.due = time + progress.interval;
                dirty        = true;
            }
            if (visible && (dirty || time / 1000 >= next)) {
                dirty = false;
                draw();
                next = std::max(time / 1000 + 1.0 / 120, now() / 1000 + context->GetNextUpdateDelay());
            }
            double wait  = -1;
            auto   until = [&](double milliseconds) {
                const auto value = std::clamp(milliseconds, 0.0, 3600000.0);
                wait             = wait < 0 ? value : std::min(wait, value);
            };
            if (dirty && visible) until(0);
            if (visible && std::isfinite(next)) until(next * 1000 - now());
            for (const auto& timer : platform.timers)
                if (timer.interval > 0) until(timer.due - now());
            return wait;
        }
    };
    App app;

    // Nothing may unwind into the page: a C++ exception there would stop its event loop.
    template <class Body>
    auto guarded(Body body, decltype(body()) fallback) {
        try {
            return body();
        } catch (const std::exception& e) {
            js_error(e.what());
        }
        return fallback;
    }

    int modifiers(int bits) {
        int result = 0;
        if (bits & 1) result |= Rml::Input::KM_CTRL;
        if (bits & 2) result |= Rml::Input::KM_SHIFT;
        if (bits & 4) result |= Rml::Input::KM_ALT;
        return result;
    }

    // KeyboardEvent.code, so that shortcuts do not depend on the keyboard layout's characters.
    Key workbenchKey(const std::string& code) {
        static const std::map<std::string, Key> keys{
            {"Escape", Key::Escape},   {"Enter", Key::Enter},         {"NumpadEnter", Key::Enter},
            {"Space", Key::Space},     {"Tab", Key::Tab},             {"ArrowUp", Key::Up},
            {"ArrowDown", Key::Down},  {"ArrowLeft", Key::Left},      {"ArrowRight", Key::Right},
            {"Home", Key::Home},       {"End", Key::End},             {"F4", Key::F4},
            {"F5", Key::F5},           {"KeyC", Key::C},              {"KeyD", Key::D},
            {"KeyF", Key::F},          {"KeyK", Key::K},              {"KeyN", Key::N},
            {"KeyR", Key::R},          {"Digit1", Key::Digit1},       {"Digit2", Key::Digit2},
            {"Digit3", Key::Digit3},   {"Digit4", Key::Digit4},       {"Digit5", Key::Digit5},
            {"Digit6", Key::Digit6}
        };
        const auto found = keys.find(code);
        return found == keys.end() ? Key::None : found->second;
    }
    Rml::Input::KeyIdentifier editingKey(const std::string& code) {
        using namespace Rml::Input;
        if (code.size() == 4 && code.starts_with("Key")) return KeyIdentifier(KI_A + (code[3] - 'A'));
        if (code.size() == 6 && code.starts_with("Digit")) return KeyIdentifier(KI_0 + (code[5] - '0'));
        static const std::map<std::string, KeyIdentifier> keys{
            {"Escape", KI_ESCAPE}, {"Enter", KI_RETURN},   {"NumpadEnter", KI_NUMPADENTER}, {"Space", KI_SPACE},
            {"Tab", KI_TAB},       {"ArrowUp", KI_UP},     {"ArrowDown", KI_DOWN},          {"ArrowLeft", KI_LEFT},
            {"ArrowRight", KI_RIGHT}, {"Home", KI_HOME},   {"End", KI_END},                 {"PageUp", KI_PRIOR},
            {"PageDown", KI_NEXT}, {"Backspace", KI_BACK}, {"Delete", KI_DELETE},           {"Insert", KI_INSERT},
            {"F4", KI_F4},         {"F5", KI_F5}
        };
        const auto found = keys.find(code);
        return found == keys.end() ? KI_UNKNOWN : found->second;
    }
} // namespace

extern "C" {
// Set-up, in this order: nl_init, nl_font for every face, nl_icons, nl_open.
EMSCRIPTEN_KEEPALIVE int nl_init(int width, int height, float ratio) {
    return guarded(
        [&] {
            EmscriptenWebGLContextAttributes attributes;
            emscripten_webgl_init_context_attributes(&attributes);
            attributes.majorVersion = 2;
            attributes.alpha = attributes.depth = attributes.antialias = false;
            const auto gl = emscripten_webgl_create_context("#workbench", &attributes);
            if (gl <= 0 || emscripten_webgl_make_context_current(gl) != EMSCRIPTEN_RESULT_SUCCESS)
                throw std::runtime_error("浏览器不支持 WebGL 2");
            app.renderer = std::make_unique<Renderer>();
            if (!*app.renderer) throw std::runtime_error("WebGL 渲染器初始化失败");
            Rml::SetSystemInterface(&app.system);
            Rml::SetRenderInterface(app.renderer.get());
            if (!Rml::Initialise()) throw std::runtime_error("RmlUi 初始化失败");
            app.size = {width, height};
            app.ratio = ratio;
            app.context = Rml::CreateContext("desktop", app.size);
            if (!app.context) throw std::runtime_error("RmlUi context failed");
            app.context->SetDensityIndependentPixelRatio(ratio);
            app.platform.wake = [] {
                if (!app.desktop) return;
                app.desktop->receive();
                app.settle();
            };
            return 1;
        },
        0
    );
}
// The data must stay allocated: the font engine keeps pointing into it.
EMSCRIPTEN_KEEPALIVE int nl_font(const Rml::byte* data, int size, const char* family, int bold, int fallback) {
    using namespace Rml::Style;
    return Rml::LoadFontFace(
        Rml::Span<const Rml::byte>(data, std::size_t(size)), family, FontStyle::Normal,
        bold ? FontWeight::Bold : FontWeight::Normal, fallback != 0
    );
}
// A font arrived after the page was laid out.
EMSCRIPTEN_KEEPALIVE void nl_fonts_changed() {
    Rml::ReleaseFontResources();
    app.dirty = true;
}
EMSCRIPTEN_KEEPALIVE void nl_icons(const std::uint8_t* pixels, int width, int height) {
    app.renderer->icons = premultiply(pixels, width, height);
}
// projects is the stored project file, or empty when there is none yet.
EMSCRIPTEN_KEEPALIVE int nl_open(const char* projects) {
    return guarded(
        [&] {
            const auto file = nl::gui::homeDirectory() / "environments.json";
            std::filesystem::create_directories(file.parent_path());
            if (*projects) std::ofstream(file, std::ios::binary) << projects;
            app.stored   = projects;
            app.document = app.context->LoadDocumentFromMemory(std::string(nl::embedded::desktopMarkup()), "desktop.rml");
            if (!app.document) throw std::runtime_error("Cannot load desktop document");
            // Of the window buttons only full screen and sign out mean something on a page.
            app.document->GetElementById("min")->SetProperty("display", "none");
            app.desktop =
                std::make_unique<Desktop>(app.platform, *app.context, *app.document, app.renderer->preview, false);
            app.document->Show();
            app.settle();
            return 1;
        },
        0
    );
}

EMSCRIPTEN_KEEPALIVE double nl_frame() {
    return guarded([] { return app.frame(); }, 1000.0);
}
EMSCRIPTEN_KEEPALIVE void nl_resize(int width, int height, float ratio) {
    app.size    = {width, height};
    app.ratio   = ratio;
    app.resized = app.dirty = true;
    app.desktop->dismissPopups();
}
EMSCRIPTEN_KEEPALIVE void nl_visible(int visible) {
    app.visible = visible != 0;
    app.desktop->visible(app.visible);
    app.dirty = true;
}
EMSCRIPTEN_KEEPALIVE void nl_theme() {
    app.desktop->theme();
    app.dirty = true;
}
EMSCRIPTEN_KEEPALIVE void nl_blur() {
    app.desktop->dismissPopups();
    app.desktop->cancelDrag();
    app.context->ProcessMouseLeave();
    app.dirty = true;
}

// kind: 0 down, 1 move, 2 up, 3 double click (after its down)
EMSCRIPTEN_KEEPALIVE void nl_pointer(int kind, float x, float y, int button, int bits) {
    guarded(
        [&] {
            const Pointer kinds[]  = {Pointer::Down, Pointer::Move, Pointer::Up, Pointer::DoubleClick};
            const int     state    = modifiers(bits);
            const bool    consumed = (kind == 1 || button == 0) && app.desktop->mouse(kinds[kind], int(x), int(y));
            if (!consumed) {
                app.context->ProcessMouseMove(int(x), int(y), state);
                if (kind == 0 || kind == 3) app.context->ProcessMouseButtonDown(button, state);
                if (kind == 2) app.context->ProcessMouseButtonUp(button, state);
            }
            app.settle();
            return 0;
        },
        0
    );
}
// Distances in canvas pixels.
EMSCRIPTEN_KEEPALIVE void nl_wheel(float x, float y, int bits) {
    const float line = 80 * app.ratio;
    app.context->ProcessMouseWheel(Rml::Vector2f(x / line, y / line), modifiers(bits));
    app.settle();
}
EMSCRIPTEN_KEEPALIVE void nl_key(const char* code, int bits) {
    guarded(
        [&] {
            KeyPress press;
            press.key     = workbenchKey(code);
            press.command = press.control = (bits & 1) != 0;
            press.shift   = (bits & 2) != 0;
            press.alt     = (bits & 4) != 0;
            if (!app.desktop->key(press)) {
                app.context->ProcessKeyDown(editingKey(code), modifiers(bits));
                if (press.key == Key::Enter && !press.command) app.context->ProcessTextInput('\n');
            }
            app.settle();
            return 0;
        },
        0
    );
}
EMSCRIPTEN_KEEPALIVE void nl_text(const char* text) {
    app.context->ProcessTextInput(Rml::String(text));
    app.settle();
}
EMSCRIPTEN_KEEPALIVE void nl_paste(const char* text) {
    app.system.clipboard = text;
    app.context->ProcessKeyDown(Rml::Input::KI_V, Rml::Input::KM_CTRL);
    app.settle();
}

// What the server answered to run(): {command, device, code, payload, milliseconds}, with the
// decoded screenshot if there was one.
EMSCRIPTEN_KEEPALIVE void nl_reply(const char* text, const std::uint8_t* pixels, int width, int height) {
    guarded(
        [&] {
            auto           data = Json::parse(text);
            nl::gui::Reply reply;
            reply.command      = data.at("command").get<std::string>();
            reply.device       = data.at("device").get<std::string>();
            reply.code         = data.at("code").get<int>();
            reply.payload      = std::move(data.at("payload"));
            reply.milliseconds = data.value("milliseconds", 0.0);
            reply.preview      = premultiply(pixels, width, height);
            if (auto* bridge = nl::gui::Bridge::active()) bridge->deliver(std::move(reply));
            return 0;
        },
        0
    );
}
EMSCRIPTEN_KEEPALIVE void nl_snapshot(const char* text) {
    guarded(
        [&] {
            if (auto* bridge = nl::gui::Bridge::active()) bridge->deliver(Json::parse(text));
            return 0;
        },
        0
    );
}

// The folder dialog closed. For a project file its content comes along, because the importer reads it.
EMSCRIPTEN_KEEPALIVE void nl_picked(int folders, const char* paths, const char* content) {
    guarded(
        [&] {
            for (const auto& path : Json::parse(paths))
                app.platform.picked.push_back(nl::pathFromUtf8(path.get<std::string>()));
            if (app.platform.picked.empty()) return 0;
            const auto file = app.platform.picked.front();
            if (!folders) {
                std::filesystem::create_directories(file.parent_path());
                std::ofstream(file, std::ios::binary) << content;
            }
            try {
                app.desktop->action(folders ? "addDir" : "import");
            } catch (const std::exception& e) {
                if (auto* line = app.document->GetElementById("editError"))
                    line->SetInnerRML(Rml::StringUtilities::EncodeRml(e.what()));
            }
            app.platform.picked.clear();
            app.settle();
            return 0;
        },
        0
    );
}
} // extern "C"

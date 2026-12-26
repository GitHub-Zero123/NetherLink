#include "storage.hpp"
#include "program_cache.hpp"
#include "trace_profile.hpp"
#include "silent_packs.hpp"
#include "mappings.hpp"
#include "window.hpp"
#include "presentation.hpp"
#include "textbox.hpp"
#include <dwmapi.h>
#include <array>
#include <iostream>

namespace {
    void check(bool valid) {
        if (!valid) throw std::runtime_error("native APK host regression");
    }

    void traceProfile() {
        using namespace apk;
        const std::filesystem::path file = "nl-trace-test.bin";
        TraceProfile                profile;
        profile.identity = "image1";
        profile.images.push_back({0x10000, 256, "fixture"});
        profile.seeds.push_back({0x10000, 0, 20, 1, 18, 2});
        check(profile.valid() && profile.seeds[0].preferTaken());
        check(profile.save(file));
        profile.seeds.clear();
        check(profile.load(file) && profile.seeds.size() == 1 && profile.seeds[0].taken == 18);
        profile.seeds[0].taken = 17;
        check(!profile.seeds[0].preferTaken());
        profile.seeds[0].pc += 2;
        check(!profile.valid());
        profile.seeds[0].pc = 0x10100;
        check(!profile.valid());
        profile.identity = "other";
        check(!profile.load(file) && profile.seeds.empty());
        profile.identity = "image1";
        std::ofstream(file, std::ios::binary) << "corrupt";
        check(!profile.load(file));
        check(TraceProfile::forward(0xb4000060) == 3 && TraceProfile::forward(0x36000060) == 3);
        check(!TraceProfile::forward(0x54ffffe1) && !TraceProfile::forward(0x5400006e));
    }

    void programCache() {
        using namespace apk;
        const std::filesystem::path path = "nl-program-test.bin";
        const string                key("a\0b", 3);
        ProgramCache                cache;
        Bytes                       data{1, 2, 0, 4}, out(4, 0);
        cache.put(key, data);
        check(!cache.get("a", out.data(), out.size()));
        check(cache.get(key, nullptr, 0) == 4);
        check(cache.get(key, out.data(), 3) == 4 && out[0] == 0);
        check(cache.get(key, out.data(), 4) == 4 && data == out);
        check(cache.save(path));
        cache.put(key, Bytes{4, 3, 2, 1});
        check(cache.save(path));
        ProgramCache warm;
        check(warm.load(path) && !warm.writes);
        check(warm.get(key, out.data(), 4) == 4 && out.front() == 4 && out.back() == 1);
        // An incomplete or modified record must never reach the driver.
        std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(-1, std::ios::end).put(9);
        f.close();
        ProgramCache broken;
        check(!broken.load(path) && !broken.get(key, out.data(), 4));
        std::ofstream(path, std::ios::binary) << "bad";
        check(!broken.load(path));
        for (size_t i = 0; i < ProgramCache::maxEntries + 1; ++i) broken.put(std::to_string(i), data);
        check(!broken.get("0", nullptr, 0) && broken.get("1", nullptr, 0) == 4);
    }
    void textBox() {
        using namespace apk;
        TextBox            box;
        std::wstring       clipboard;
        const std::wstring mixed = L"A\u77f3\U0001f642";
        check(utf16(utf8(mixed)) == mixed);
        box.show(mixed, 5, true, false, false);
        check(box.visible && box.text() == mixed && box.caret() == 4);
        box.setCaret(3);
        check(box.caret() == 2);
        check(box.edit(112, false, false, clipboard) && box.text() == L"A\u77f3");
        check(!box.character(0xd83d) && box.character(0xde42));
        check(box.text() == mixed && box.caret() == 4);
        check(!box.character(0xd83d) && !box.character(0xde42));
        check(box.edit(67, false, false, clipboard) && box.text() == L"A\u77f3");
        box.edit(21, true, false, clipboard);
        check(box.character(L'B') && box.text() == L"AB");
        check(!box.character(L'\n'));
        box.edit(29, false, true, clipboard);
        check(box.edit(52, false, true, clipboard) && box.text().empty() && clipboard == L"AB");
        check(box.edit(50, false, true, clipboard) && box.text() == clipboard);
        box.setCaret(-1);
        check(!box.caret());
        box.setCaret(1000);
        check(box.caret() == 2);
        box.show(L"", 3, true, true, false);
        check(!box.character(L'c') && box.replace(L"1a234") && box.text() == L"123");
        box.show(L"", 0, false, false, true);
        check(box.character(L'\n'));
        check(!box.character(0xd83d));
        box.hide();
        check(!box.visible);
        box.show(L"x", 30, true, false, false);
        check(!box.character(0xde42) && box.text() == L"x");
    }
    void soundCatalog() {
        using namespace apk;
        struct Pack final : Source {
            bool contains(const string& key) const override {
                return !key.starts_with("assets/assets/resource_packs/missing/");
            }
            size_t              size(const string&) const override { return 3; }
            Bytes               read(const string&, size_t) override { return {1, 2, 3}; }
            std::vector<string> list(string_view) const override { return {"pack"}; }
        } source;
        SilentPacks silent(source);
        string      path = "assets/assets/resource_packs/vanilla/sounds/sound_definitions.json";
        check(silent.contains(path) && silent.size(path) == 2 && silent.read(path, 2) == Bytes{'{', '}'});
        check(source.size(path) == 3 && source.read(path, 3) == Bytes{1, 2, 3});
        check(!silent.contains("assets/assets/resource_packs/missing/sounds/sound_definitions.json"));
        check(silent.read("assets/misc/sounds/sound_definitions.json", 3) == Bytes{1, 2, 3});
        check(silent.list("") == source.list(""));
        bool rejected = false;
        try {
            silent.read(path, 1);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        check(rejected);
    }
    void gameControls() {
        using namespace apk;
        check(
            Window::keyCode('W') == 51 && Window::keyCode('A') == 29 && Window::keyCode('S') == 47
            && Window::keyCode('D') == 32
        );
        check(Window::keyCode(VK_ESCAPE) == 111 && Window::keyCode(VK_SPACE) == 62 && Window::keyCode(VK_SHIFT) == 59);
        GameInput controls;
        controls.gameplay(true);
        controls.beginKey(Window::keyCode('W'), 42);
        check(controls.canPair(42));
        for (unsigned key : {unsigned('E'), unsigned('T'), unsigned(VK_OEM_2), unsigned(VK_ESCAPE)}) {
            controls.beginKey(Window::keyCode(key), 42);
            check(!controls.canPair(42) && !controls.canPair(161) && controls.canPair(162));
            controls.beginKey(Window::keyCode(key), 200);
            controls.gameplay(false);
            check(!controls.canPair(400));
            controls.gameplay(true);
            check(controls.canPair(201));
        }
        controls.beginKey(Window::keyCode('E'), UINT_MAX - 20);
        check(!controls.canPair(0) && controls.canPair(99));
        InputQueue queue;
        queue.push({Input::move, 0, 0, false, true, 3, -9});
        queue.push({Input::move, 0, 0, false, true, 5, 4});
        queue.push({Input::key, 51, 17, true});
        queue.push({Input::move, 0, 0, false, false, 110, 320});
        queue.push({Input::move, 0, 0, false, false, 300, 200});
        queue.push({Input::resize, 1500, 950});
        queue.push({Input::resize, 2880, 1659});
        auto batch = queue.take();
        check(batch.size() == 4 && batch[0].x == 8 && batch[0].y == -5);
        check(batch[1].down && batch[2].x == 300 && batch[2].y == 200);
        check(batch[3].code == 2880 && batch[3].scan == 1659 && queue.take().empty());
        for (int i = 0; i < 257; i++) queue.push({Input::key, 51, 17, true});
        auto overflow = queue.take();
        check(overflow.size() == 2 && overflow.front().kind == Input::release);

        Presentation screen;
        screen.resize(2880, 1659);
        check(screen.drawWidth == 2880 && screen.drawHeight == 1620 && screen.top == 20);
        float x = 1440, y = 830;
        check(screen.pointer(x, y) && x == 640 && y == 360);
        x = 100;
        y = 5;
        check(!screen.pointer(x, y));
        screen.resize(0, 0);
        check(screen.drawWidth == 2880 && screen.drawHeight == 1620);
        for (auto [w, h] : {std::pair{1281, 720}, {1920, 720}, {640, 480}, {2879, 1659}, {721, 993}, {1280, 720}}) {
            screen.resize(w, h);
            check(screen.left >= 0 && screen.top >= 0 && screen.left + screen.drawWidth <= w
                  && screen.top + screen.drawHeight <= h);
            check(std::abs(screen.drawWidth * 9 - screen.drawHeight * 16) <= 8);
            x = screen.left + screen.drawWidth / 2.f;
            y = screen.top + screen.drawHeight / 2.f;
            check(screen.pointer(x, y) && x == 640 && y == 360);
            x = float(screen.left);
            y = float(screen.top);
            check(screen.pointer(x, y) && x == 0 && y == 0);
            x = float(screen.left + screen.drawWidth);
            y = float(screen.top);
            check(!screen.pointer(x, y));
            x = float(screen.left);
            y = float(screen.top + screen.drawHeight);
            check(!screen.pointer(x, y));
        }
    }
    // Requires an interactive desktop. Only run on explicit --window.
    void windowLifecycle() {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        HWND handle;
        {
            apk::Window window;
            handle = window.handle();
            RECT client{};
            check(IsWindowVisible(handle) && GetClientRect(handle, &client));
            check(client.right == 1280 && client.bottom == 720);
            const auto child = window.surfaceHandle();
            auto verifySurface = [&]() {
                check(IsWindowVisible(child) && GetParent(child) == handle && !IsWindowEnabled(child));
                RECT area{}, rect{};
                check(GetClientRect(handle, &area) && GetWindowRect(child, &rect));
                MapWindowPoints(nullptr, handle, reinterpret_cast<POINT*>(&rect), 2);
                apk::Presentation fit;
                fit.resize(area.right, area.bottom);
                check(rect.left == fit.left && rect.top == fit.top && rect.right == fit.left + fit.drawWidth
                      && rect.bottom == fit.top + fit.drawHeight);
            };
            verifySurface();
            RECT outer{};
            check(GetWindowRect(handle, &outer));
            const int frameWidth  = outer.right - outer.left - client.right;
            const int frameHeight = outer.bottom - outer.top - client.bottom;
            // Start with the one-pixel drag that previously lost the D3D device.
            for (auto [w, h] : {std::pair{1281, 720}, {701, 873}, {1400, 600}, {1280, 720}}) {
                check(SetWindowPos(handle, nullptr, 0, 0, w + frameWidth, h + frameHeight,
                                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
                check(GetClientRect(handle, &client) && client.right == w && client.bottom == h);
                verifySurface();
                check(ChildWindowFromPointEx(handle, {w / 2, h / 2}, CWP_SKIPDISABLED) == handle);
            }
            auto style = GetWindowLongPtrW(handle, GWL_STYLE);
            check((style & WS_MAXIMIZEBOX) && (style & WS_THICKFRAME));
            window.input.take();
            check(SendMessageTimeoutW(handle, WM_SYSCOMMAND, SC_MAXIMIZE, 0, SMTO_ABORTIFHUNG, 3000, nullptr) != 0);
            check(IsZoomed(handle));
            verifySurface();
            check(GetClientRect(handle, &client));
            auto events = window.input.take();
            check(std::any_of(events.begin(), events.end(), [&](auto e) {
                return e.kind == apk::Input::resize && e.code == client.right && e.scan == client.bottom;
            }));
            check(SendMessageTimeoutW(handle, WM_SYSCOMMAND, SC_RESTORE, 0, SMTO_ABORTIFHUNG, 3000, nullptr) != 0);
            check(GetClientRect(handle, &client) && client.right == 1280 && client.bottom == 720);
            auto toggle = [&](LPARAM flags = 0) {
                check(SendMessageTimeoutW(handle, WM_KEYDOWN, VK_F11, flags, SMTO_ABORTIFHUNG, 3000, nullptr) != 0);
            };
            auto        monitor = MonitorFromWindow(handle, MONITOR_DEFAULTTONEAREST);
            MONITORINFO display{sizeof(MONITORINFO)};
            check(GetMonitorInfoW(monitor, &display));
            toggle();
            verifySurface();
            toggle(1ll << 30); // auto-repeat must not immediately leave fullscreen
            check(!(GetWindowLongPtrW(handle, GWL_STYLE) & WS_CAPTION));
            check(
                GetClientRect(handle, &client) && client.right == display.rcMonitor.right - display.rcMonitor.left
                && client.bottom == display.rcMonitor.bottom - display.rcMonitor.top
            );
            toggle();
            check((GetWindowLongPtrW(handle, GWL_STYLE) & WS_CAPTION) != 0);
            check(GetClientRect(handle, &client) && client.right == 1280 && client.bottom == 720);
            verifySurface();
            // Exercise live changes without writing to the user's registry.
            BOOL initial = FALSE;
            if (SUCCEEDED(DwmGetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &initial, sizeof(initial)))) {
                for (UINT msg : {WM_SETTINGCHANGE, WM_THEMECHANGED}) {
                    const BOOL opposite = !initial;
                    check(SUCCEEDED(
                        DwmSetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &opposite, sizeof(opposite))
                    ));
                    BOOL changed = initial;
                    check(
                        SUCCEEDED(
                            DwmGetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &changed, sizeof(changed))
                        )
                        && bool(changed) == bool(opposite)
                    );
                    check(SendMessageTimeoutW(handle, msg, 0, 0, SMTO_ABORTIFHUNG, 2000, nullptr) != 0);
                    BOOL restored = opposite;
                    check(
                        SUCCEEDED(
                            DwmGetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &restored, sizeof(restored))
                        )
                        && bool(restored) == bool(initial)
                    );
                }
                std::cout << "caption=" << (initial ? "dark" : "light") << " theme notifications passed\n";
            } else std::cout << "DWM theme query unavailable; skipped caption checks\n";
            window.update(123, 245);
            wchar_t caption[128]{};
            for (unsigned attempt = 0; attempt < 100; attempt++) {
                GetWindowTextW(handle, caption, 128);
                if (std::wstring_view(caption).ends_with(L"24.5 FPS  |  frame 123")) break;
                Sleep(10);
            }
            check(std::wstring_view(caption).ends_with(L"24.5 FPS  |  frame 123"));
            check(SendMessageTimeoutW(handle, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 2000, nullptr) != 0);
            // The rendering thread still owns the EGL surface at this point.
            check(window.closed() && !IsWindowVisible(handle) && IsWindow(handle));
        }
        check(!IsWindow(handle));
    }

    template <class F>
    void rejects(F fn) {
        try {
            fn();
        } catch (const std::runtime_error&) {
            return;
        }
        throw std::runtime_error("invalid archive accepted");
    }

    // Single raw-deflate ZIP entry "assets/a": "abc". No APK, Android SDK or interpreter required.
    void fixture(bool corrupt) {
        std::ofstream file("nl-archive-test.zip", std::ios::binary);
        auto          u16    = [&](uint16_t v) { file.write(reinterpret_cast<const char*>(&v), 2); };
        auto          u32    = [&](uint32_t v) { file.write(reinterpret_cast<const char*>(&v), 4); };
        auto          common = [&] {
            u16(20);
            u16(0);
            u16(8);
            u32(0);
            u32(corrupt ? 0 : 0x352441c2);
            u32(5);
            u32(3);
            u16(8);
            u16(0);
        };
        u32(0x04034b50);
        common();
        file.write("assets/a\x4b\x4c\x4a\x06\x00", 13);
        u32(0x02014b50);
        u16(20);
        common();
        u16(0);
        u16(0);
        u16(0);
        u32(0);
        u32(0);
        file.write("assets/a", 8);
        u32(0x06054b50);
        u32(0);
        u16(1);
        u16(1);
        u32(54);
        u32(43);
        u16(0);
        file.close();
        check(file.good());
    }
} // namespace

int main(int argc, char** argv) {
    using namespace apk;
    try {
        if (argc == 2 && string_view(argv[1]) == "--window") {
            windowLifecycle();
            return 0;
        }
        check(argc == 1);
        traceProfile();
        programCache();
        gameControls();
        textBox();
        soundCatalog();
        // Large PROT_NONE reservations cost no backing memory. Splitting one with
        // MAP_FIXED must not free the adjacent reservations or lose protected data.
        Mappings mappings;
        using Change = std::array<Addr, 4>;
        std::vector<Change> calls;
        auto change = [&](Addr p, Addr length, unsigned mode, int op) { calls.push_back({p, length, mode, Addr(op)}); };
        auto p      = mappings.apply("mmap", 0, 1ull << 32, 0, 0x4022, change);
        check(p == Mappings::low && calls.empty());
        auto mid = p + 4096;
        check(mappings.apply("mmap", mid, 8192, 3, 0x32, change) == mid);
        check(calls.size() == 1 && calls.back() == Change{mid, 8192, 3, 0});
        mappings.apply("mprotect", mid, 4096, 0, 0, change);
        check(calls.back() == Change{mid, 4096, 0, 2});
        mappings.apply("mprotect", mid, 4096, 3, 0, change);
        check(calls.back() == Change{mid, 4096, 3, 2});
        mappings.apply("munmap", mid, 4096, 0, 0, change);
        check(calls.back() == Change{mid, 4096, 0, 1});
        rejects([&] { mappings.apply("mprotect", mid, 8192, 3, 0, change); });
        rejects([&] { mappings.apply("mmap", 4096, 4096, 3, 0x32, change); });
        rejects([&] { mappings.apply("mmap", 0, Mappings::limit, 3, 0x22, change); });
        check(calls.size() == 4);
        mappings.apply("munmap", p, 4096, 0, 0, change);
        check(calls.size() == 4);
        fixture(false);
        {
            Archive source("nl-archive-test.zip");
            check(source.size("assets/a") == 3 && source.read("assets/a", 3) == Bytes{'a', 'b', 'c'});
            auto copy = source.read("assets/a", 3);
            copy[0]   = 'X';
            check(source.read("assets/a", 3) == Bytes{'a', 'b', 'c'});
            check(source.list("assets/") == std::vector<string>{"a"} && source.list("not/a/pack").empty());
            rejects([&] { source.read("assets/a", 2); });
            rejects([&] { source.read("missing", 10); });
            auto fs = memoryStorage(source);
            check(normalize("data//./files/") == "/data/files");
            check(normalize("/data/files/../x").empty() && normalize("C:\\x").empty());
            check(!fs->create("/data/private", false) && !fs->create("/data/files/../x", false));
            check(!fs->create("/data/files/missing/x", true));
            check(fs->install("assets", "/data/files/pkg", true));
            check(fs->list("/data/files/pkg") == std::vector<string>{"a"});
            auto path = "/data/files/pkg/a";
            auto f    = fs->find(path);
            check(f && f->asset == "assets/a" && f->data.empty());
            check(!fs->rename(path, "/data/private") && !fs->rename("/data/files/pkg", "/data/files/pkg/sub"));
            check(fs->rename("/data/files/pkg", "/data/files/new"));
            check(!fs->find(path) && fs->find("/data/files/new/a") == f);
            check(fs->rename("/data/files/new", "/data/files/pkg"));
            check(!fs->remove("/data/files/pkg") && fs->remove(path) && fs->remove("/data/files/pkg"));
            check(!fs->find(path) && source.contains("assets/a"));
        }
        fixture(true);
        rejects([] {
            Archive source("nl-archive-test.zip");
            source.read("assets/a", 3);
        });
        std::ofstream("nl-archive-test.zip", std::ios::binary) << "bad";
        rejects([] { Archive source("nl-archive-test.zip"); });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

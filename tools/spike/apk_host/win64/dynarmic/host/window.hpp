#pragma once
#include "input.hpp"
#include "presentation.hpp"
#include <windows.h>
#include <atomic>
#include <future>
#include <thread>

namespace apk {
    // Win32 stays responsive even when a guest load blocks for seconds.
    class Window {
    public:
        Window();
        ~Window();
        HWND       handle() const { return hwnd; }
        HWND       surfaceHandle() const { return surface; }
        bool       closed() const { return closing.load(); }
        InputQueue input;
        void       gameplay(bool active);
        void       textInput(bool enabled);
        void       update(unsigned frames, unsigned fpsTenths);
        static int keyCode(unsigned key);

    private:
        static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
        void                    pump(std::promise<HWND> ready);
        void                    toggleFullscreen(HWND);
        void                    releaseMouse(HWND);
        void                    clip(HWND);
        void                    grab(HWND);
        void                    onInput(HWND, UINT, WPARAM, LPARAM);
        bool                    fullscreen{}, inGame{}, captured{}, eatClick{}, rawMouse{};
        WINDOWPLACEMENT         placement{sizeof(WINDOWPLACEMENT)};
        std::atomic<bool>       closing{};
        bool                    editing{}, composing{};
        bool                    resumeOnHud{};
        HWND                    hwnd{}, surface{};
        Presentation            content;
        std::thread             ui;
    };
} // namespace apk

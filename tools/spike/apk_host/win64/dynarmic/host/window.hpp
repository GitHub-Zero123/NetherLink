#pragma once
#include <windows.h>
#include <atomic>
#include <future>
#include <thread>

namespace apk {
    // The guest can spend seconds in one load operation. Pump Win32 messages
    // independently, but keep EGL and the guest on their original thread.
    class Window {
    public:
        Window();
        ~Window();
        HWND handle() const { return hwnd; }
        bool closed() const { return closing.load(); }
        void update(unsigned frames, unsigned fpsTenths);

    private:
        static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
        void                    pump(std::promise<HWND> ready);
        std::atomic<bool>       closing{};
        HWND                    hwnd{};
        std::thread             ui;
    };
} // namespace apk

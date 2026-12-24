#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace nl::gui {

    // Keys the workbench reacts to itself; text editing goes straight to RmlUi.
    enum class Key {
        None,
        Escape,
        Enter,
        Space,
        Tab,
        Up,
        Down,
        Left,
        Right,
        Home,
        End,
        F4,
        F5,
        C,
        D,
        F,
        K,
        N,
        R,
        Digit1,
        Digit2,
        Digit3,
        Digit4,
        Digit5,
        Digit6
    };
    struct KeyPress {
        Key  key     = Key::None;
        bool command = false; // the shortcut modifier: Ctrl on Windows, Command on macOS
        bool control = false, alt = false, shift = false;
    };
    enum class Pointer { Down, Move, Up, DoubleClick };
    enum class Hit { Client, Caption, MaximizeButton };
    enum class Timer { Live = 1, Progress = 2 };

    // What the workbench needs from the operating system. One implementation per window host.
    class Platform {
    public:
        virtual ~Platform() = default;

        // macOS window chrome (native traffic lights) and shortcut labels.
        virtual bool macStyle() const = 0;

        virtual bool systemDark()         = 0;
        virtual bool animations()         = 0;
        virtual void frameDark(bool dark) = 0;

        // Modal. The default answer is "no".
        virtual bool                               confirm(const std::string& question) = 0;
        virtual std::vector<std::filesystem::path> pick(bool folders)                   = 0;
        virtual void                               openUrl(const std::string& url)      = 0;
        // Shows a file in Explorer or Finder. Never opens it: the name came from a device log.
        virtual void reveal(const std::filesystem::path& file) = 0;

        virtual void minimize()       = 0;
        virtual void toggleMaximize() = 0;
        virtual void close()          = 0;
        virtual bool maximized()      = 0;

        // Repeats until stopped; starting a running timer restarts it.
        virtual void startTimer(Timer timer, int milliseconds) = 0;
        virtual void stopTimer(Timer timer)                    = 0;
        virtual void capturePointer(bool capture)              = 0;

        // Returns a callback that wakes the UI loop from any thread, so it can drain the bridge.
        virtual std::function<void()> waker() = 0;
    };

} // namespace nl::gui

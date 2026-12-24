#pragma once
#include "platform.hpp"
#include <windows.h>

namespace nl::gui {

    // Posted by the waker; the window procedure drains the bridge when it arrives.
    inline constexpr UINT messageData = WM_APP + 44;

    class Win32Platform final : public Platform {
    public:
        // The window is created after this object, so the handle is read when used.
        explicit Win32Platform(const HWND& window) : window_(window) {}

        bool                               macStyle() const override { return false; }
        bool                               systemDark() override;
        bool                               animations() override;
        void                               frameDark(bool dark) override;
        bool                               confirm(const std::string& question) override;
        std::vector<std::filesystem::path> pick(bool folders) override;
        void                               openUrl(const std::string& url) override;
        void                               reveal(const std::filesystem::path& file) override;
        void                               minimize() override;
        void                               toggleMaximize() override;
        void                               close() override;
        bool                               maximized() override;
        void                               startTimer(Timer timer, int milliseconds) override;
        void                               stopTimer(Timer timer) override;
        void                               capturePointer(bool capture) override;
        std::function<void()>              waker() override;

    private:
        const HWND& window_;
    };

} // namespace nl::gui

#pragma once
#include <filesystem>
#include <string>

namespace nl::gui {
    // One workbench per state directory: two would poll the same daemon and could send the
    // same phone conflicting commands. NLK_HOME gives another directory, and so another one.
    class InstanceLock {
    public:
        explicit InstanceLock(const std::filesystem::path& home);
        ~InstanceLock();
        InstanceLock(const InstanceLock&)            = delete;
        InstanceLock& operator=(const InstanceLock&) = delete;

        [[nodiscard]] bool held() const { return held_; }
        // Windows: the holder marks its window, and a later start brings that window to the front.
        void claim(void* window) const;
        bool reveal() const;
        // Elsewhere there is no window to look up: the holder's process id, 0 on Windows.
        [[nodiscard]] long owner() const { return owner_; }

    private:
        bool held_  = true; // never keep the user out because the lock itself could not be made
        long owner_ = 0;
#ifdef _WIN32
        std::wstring name_;
        void*        mutex_ = nullptr;
#else
        int file_ = -1;
#endif
    };
} // namespace nl::gui

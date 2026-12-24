#include "single_instance.hpp"

#ifdef _WIN32
#include <windows.h>
#include <cwctype>
#else
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace nl::gui {
#ifdef _WIN32
    namespace {
        struct Search {
            const wchar_t* name;
            HWND           found;
        };
        BOOL CALLBACK match(HWND window, LPARAM data) {
            auto* search = reinterpret_cast<Search*>(data);
            if (!GetPropW(window, search->name)) return TRUE;
            search->found = window;
            return FALSE;
        }
    } // namespace

    InstanceLock::InstanceLock(const std::filesystem::path& home) {
        std::error_code ec;
        auto            key = std::filesystem::absolute(home, ec).lexically_normal().generic_wstring();
        for (auto& c : key) c = static_cast<wchar_t>(std::towlower(c));
        // A mutex name may not hold a path, so it carries a hash of it.
        name_  = L"Local\\NetherLink.Workbench." + std::to_wstring(std::hash<std::wstring>{}(key));
        mutex_ = CreateMutexW(nullptr, FALSE, name_.c_str());
        held_  = !mutex_ || GetLastError() != ERROR_ALREADY_EXISTS;
    }

    InstanceLock::~InstanceLock() {
        if (mutex_) CloseHandle(mutex_);
    }

    void InstanceLock::claim(void* window) const {
        SetPropW(static_cast<HWND>(window), name_.c_str(), reinterpret_cast<HANDLE>(1));
    }

    bool InstanceLock::reveal() const {
        // The holder may still be on its way to creating the window.
        for (int attempt = 0; attempt < 20; ++attempt) {
            Search search{name_.c_str(), nullptr};
            EnumWindows(match, reinterpret_cast<LPARAM>(&search));
            if (search.found) {
                if (IsIconic(search.found)) ShowWindow(search.found, SW_RESTORE);
                SetForegroundWindow(search.found);
                return true;
            }
            Sleep(100);
        }
        return false;
    }
#else
    InstanceLock::InstanceLock(const std::filesystem::path& home) {
        std::error_code ec;
        std::filesystem::create_directories(home, ec);
        // Close-on-exec: the daemon the workbench starts must not keep the lock after it.
        file_ = ::open((home / "gui.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (file_ < 0) return;
        if (::flock(file_, LOCK_EX | LOCK_NB) != 0) {
            held_ = false;
            char text[32]{};
            if (::pread(file_, text, sizeof(text) - 1, 0) > 0) owner_ = std::atol(text);
            return;
        }
        const auto pid = std::to_string(::getpid());
        if (::ftruncate(file_, 0) == 0) (void)!::pwrite(file_, pid.data(), pid.size(), 0);
    }

    InstanceLock::~InstanceLock() {
        if (file_ >= 0) ::close(file_);
    }

    void InstanceLock::claim(void*) const {}

    bool InstanceLock::reveal() const { return false; }
#endif
} // namespace nl::gui

#include "watch.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/event.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace nl::gui {

#ifdef _WIN32
    struct DirectoryWatch::State {
        HANDLE changes = INVALID_HANDLE_VALUE;
        HANDLE quit    = nullptr;
    };

    DirectoryWatch::DirectoryWatch(const std::filesystem::path& directory) : state_(std::make_unique<State>()) {
        state_->changes = FindFirstChangeNotificationW(
            directory.c_str(),
            FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE
        );
        state_->quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    DirectoryWatch::~DirectoryWatch() {
        if (state_->quit) CloseHandle(state_->quit);
        if (state_->changes != INVALID_HANDLE_VALUE) FindCloseChangeNotification(state_->changes);
    }
    DirectoryWatch::operator bool() const { return state_->quit && state_->changes != INVALID_HANDLE_VALUE; }
    DirectoryWatch::Wake DirectoryWatch::wait(std::optional<std::chrono::milliseconds> timeout) {
        HANDLE     handles[] = {state_->quit, state_->changes};
        const auto result    = WaitForMultipleObjects(
            2,
            handles,
            FALSE,
            timeout ? static_cast<DWORD>(timeout->count()) : INFINITE
        );
        if (result == WAIT_TIMEOUT) return Wake::TimedOut;
        if (result != WAIT_OBJECT_0 + 1 || !FindNextChangeNotification(state_->changes)) return Wake::Cancelled;
        return Wake::Changed;
    }
    void DirectoryWatch::cancel() { SetEvent(state_->quit); }
#else
    // kqueue: a vnode filter on the directory, plus a user event to interrupt the wait.
    struct DirectoryWatch::State {
        int queue = -1, directory = -1;
    };

    DirectoryWatch::DirectoryWatch(const std::filesystem::path& directory) : state_(std::make_unique<State>()) {
        state_->queue     = kqueue();
        state_->directory = open(directory.c_str(), O_EVTONLY);
        if (state_->queue < 0 || state_->directory < 0) return;
        struct kevent changes[2];
        EV_SET(
            &changes[0],
            state_->directory,
            EVFILT_VNODE,
            EV_ADD | EV_CLEAR,
            NOTE_WRITE | NOTE_EXTEND | NOTE_RENAME | NOTE_DELETE,
            0,
            nullptr
        );
        EV_SET(&changes[1], 1, EVFILT_USER, EV_ADD, 0, 0, nullptr);
        if (kevent(state_->queue, changes, 2, nullptr, 0, nullptr) != 0) {
            close(state_->directory);
            state_->directory = -1;
        }
    }
    DirectoryWatch::~DirectoryWatch() {
        if (state_->directory >= 0) close(state_->directory);
        if (state_->queue >= 0) close(state_->queue);
    }
    DirectoryWatch::operator bool() const { return state_->queue >= 0 && state_->directory >= 0; }
    DirectoryWatch::Wake DirectoryWatch::wait(std::optional<std::chrono::milliseconds> timeout) {
        struct timespec limit{};
        if (timeout) {
            limit.tv_sec  = static_cast<time_t>(timeout->count() / 1000);
            limit.tv_nsec = static_cast<long>(timeout->count() % 1000) * 1000000;
        }
        struct kevent event{};
        int           count = 0;
        do {
            count = kevent(state_->queue, nullptr, 0, &event, 1, timeout ? &limit : nullptr);
        } while (count < 0 && errno == EINTR);
        if (count == 0) return Wake::TimedOut;
        if (count < 0 || event.filter == EVFILT_USER) return Wake::Cancelled;
        return Wake::Changed;
    }
    void DirectoryWatch::cancel() {
        // Without EV_CLEAR the user event stays set, so later waits return immediately too.
        struct kevent trigger;
        EV_SET(&trigger, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        kevent(state_->queue, &trigger, 1, nullptr, 0, nullptr);
    }
#endif

} // namespace nl::gui

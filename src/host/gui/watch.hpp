#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <chrono>

namespace nl::gui {

    // Blocks until a file in one directory is added, renamed or written. No polling on either OS.
    class DirectoryWatch {
    public:
        enum class Wake { Changed, TimedOut, Cancelled };
        explicit DirectoryWatch(const std::filesystem::path& directory);
        ~DirectoryWatch();
        DirectoryWatch(const DirectoryWatch&)            = delete;
        DirectoryWatch& operator=(const DirectoryWatch&) = delete;

        explicit operator bool() const;
        Wake     wait(std::optional<std::chrono::milliseconds> timeout);
        void     cancel(); // callable from any thread; every later wait returns Cancelled

    private:
        struct State;
        std::unique_ptr<State> state_;
    };

} // namespace nl::gui

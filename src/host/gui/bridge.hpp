#pragma once

#include "workspace.hpp"
#include "preview.hpp"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace nl::gui {
    std::filesystem::path homeDirectory();
    struct Reply {
        std::string command, device;
        int         code = 0;
        Json        payload;
        Preview     preview;
        double      milliseconds = 0;
    };

    // Each worker may have one outstanding delivery. The UI drains both mailboxes
    // in a single pass. A stalled renderer therefore cannot build an unbounded queue.
    class Bridge {
    public:
        // wake is called from worker threads whenever a mailbox is filled.
        Bridge(std::function<void()> wake, const std::filesystem::path& home);
        ~Bridge();
        Bridge(const Bridge&)                         = delete;
        Bridge&              operator=(const Bridge&) = delete;
        bool                 submit(Args args, const std::string& device);
        bool                 busy() const { return busy_; }
        std::optional<Reply> result();
        std::optional<Json>  snapshot();

    private:
        void                        watch(std::stop_token stop);
        void                        execute(std::stop_token stop);
        std::function<void()>       wake_;
        std::filesystem::path       home_;
        bool                        busy_ = false;
        std::mutex                  mutex_;
        std::condition_variable_any ready_;
        std::optional<Reply>        result_;
        std::optional<Json>         snapshot_;
        Args                        request_;
        std::string                 target_;
        std::jthread                watch_, worker_;
    };
} // namespace nl::gui

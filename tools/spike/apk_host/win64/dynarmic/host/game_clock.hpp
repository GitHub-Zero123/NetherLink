#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace apk {
    // Bootstrap can skip idle waits while the cold JIT fills its cache. Keep deadlines
    // in the same time domain when switching to real elapsed time for gameplay.
    class GameClock {
    public:
        using Clock = std::chrono::steady_clock;
        GameClock()
        : GameClock(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()) {}
        explicit GameClock(uint64_t initial) : base(initial) {}
        void startRealtime(Clock::time_point stamp = Clock::now()) {
            if (!anchor) anchor = stamp;
        }
        uint64_t read() const { return anchor ? at(Clock::now()) : base; }
        uint64_t at(Clock::time_point stamp) const {
            if (!anchor) return base;
            return base + std::chrono::duration_cast<std::chrono::nanoseconds>(stamp - *anchor).count();
        }
        void advanceTo(uint64_t deadline) {
            if (!anchor) base = std::max(base, deadline);
        }
        void slice() {
            if (!anchor) base += 500000;
        }
        bool realtime() const { return anchor.has_value(); }

    private:
        uint64_t                         base;
        std::optional<Clock::time_point> anchor;
    };
} // namespace apk

#pragma once
#include <algorithm>
#include <chrono>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <vector>

namespace apk {
    class FrameMeter {
    public:
        using Clock = std::chrono::steady_clock;
        struct Summary {
            double fps, p50, p95, p99, worst, onBudgetPercent, within80Percent;
        };
        explicit FrameMeter(unsigned count = 0) : count(count) { intervals.reserve(count); }
        unsigned target() const { return count; }
        void     start(Clock::time_point now) {
            last = now;
            intervals.clear();
        }
        void sample(Clock::time_point now) {
            intervals.push_back(std::chrono::duration<double, std::milli>(now - last).count());
            last = now;
        }
        Summary summary(unsigned skip = 0) const {
            if (skip >= count || intervals.size() != count) throw std::runtime_error("incomplete benchmark");
            const auto          nFrames = count - skip;
            std::vector<double> sorted(intervals.begin() + skip, intervals.end());
            std::sort(sorted.begin(), sorted.end());
            auto percentile = [&](unsigned n) { return sorted[(n * nFrames + 99) / 100 - 1]; };
            auto within     = [&](double hz) {
                return 100.0 * (std::upper_bound(sorted.begin(), sorted.end(), 1000.0 / hz) - sorted.begin()) / nFrames;
            };
            return {
                1000.0 * nFrames / std::accumulate(sorted.begin(), sorted.end(), 0.0),
                percentile(50),
                percentile(95),
                percentile(99),
                sorted.back(),
                within(60),
                within(80)
            };
        }

    private:
        unsigned            count;
        Clock::time_point   last{};
        std::vector<double> intervals;
    };

    // Never join a menu, a resize or a minimized interval into a HUD sample.
    class GameplayMeter {
        FrameMeter meter;
        unsigned   samples{};
        int        w{}, h{};

    public:
        explicit GameplayMeter(unsigned count = 600) : meter(count) {}
        std::optional<FrameMeter::Summary>
        record(FrameMeter::Clock::time_point stamp, int width, int height, bool playing) {
            if (!playing) {
                w = h = 0;
                return {};
            }
            if (w != width || h != height) {
                w       = width;
                h       = height;
                samples = 0;
                meter.start(stamp);
                return {};
            }
            meter.sample(stamp);
            if (++samples < meter.target()) return {};
            auto result = meter.summary();
            samples     = 0;
            meter.start(stamp);
            return result;
        }
    };
} // namespace apk

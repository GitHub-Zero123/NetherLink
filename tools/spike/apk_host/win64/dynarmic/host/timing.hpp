#pragma once
#include <algorithm>
#include <chrono>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace apk {
    class FrameMeter {
    public:
        using Clock = std::chrono::steady_clock;
        struct Summary {
            double fps, p50, p95, p99, worst;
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
        Summary summary() const {
            if (!count || intervals.size() != count) throw std::runtime_error("incomplete benchmark");
            auto sorted = intervals;
            std::sort(sorted.begin(), sorted.end());
            auto percentile = [&](unsigned n) { return sorted[(n * count + 99) / 100 - 1]; };
            return {
                1000.0 * count / std::accumulate(sorted.begin(), sorted.end(), 0.0),
                percentile(50),
                percentile(95),
                percentile(99),
                sorted.back()
            };
        }

    private:
        unsigned            count;
        Clock::time_point   last{};
        std::vector<double> intervals;
    };
} // namespace apk

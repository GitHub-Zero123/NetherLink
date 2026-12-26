#pragma once
#include "../cpu_api.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace apk {
    // Primary game thread only. Sampling shortens Run calls, not scheduler
    // quanta. Never allocate or throw here: a worker may still be executing.
    class Hotspots {
        uint32_t random = 5946137;
        uint64_t nextInterval() {
            random = random * 1664525u + 1013904223u;
            return 16384 + (random >> 17);
        }
        uint64_t remaining = nextInterval();

    public:
        static constexpr size_t limit = 512 * 1024;
        std::vector<uint64_t>   pcs;
        uint64_t                dropped{};
        Hotspots() { pcs.reserve(limit); }
        Hotspots(const Hotspots&)            = delete;
        Hotspots& operator=(const Hotspots&) = delete;

        int run(nldyn::Cpu* cpu, nldyn::State& state, uint64_t& budget, bool switched) noexcept {
            auto ticks = nldyn::nl_dyn_lane_ticks(cpu);
            while (budget) {
                const auto start = std::min(remaining, budget);
                auto       slice = start;
                const int  event = nldyn::nl_dyn_run(cpu, &state, &slice, switched);
                // A block can overrun its nominal slice. The returned slice
                // saturates at zero, so use the actual retired instruction count.
                const auto now    = nldyn::nl_dyn_lane_ticks(cpu);
                const auto spent  = now - ticks;
                ticks             = now;
                budget           -= std::min(budget, spent);
                remaining        -= std::min(remaining, spent);
                if (!remaining) {
                    if (pcs.size() < limit) pcs.push_back(state.pc);
                    else ++dropped;
                    remaining = nextInterval();
                }
                // A halt or an import must reach the scheduler unchanged.
                if (event || slice) return event;
                switched = false;
            }
            return 0;
        }
    };
} // namespace apk

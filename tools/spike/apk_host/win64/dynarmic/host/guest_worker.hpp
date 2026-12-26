#pragma once
#include "../cpu_api.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace apk {
    // Windows CPU-set IDs are opaque ULONGs. Group SMT siblings by physical
    // core, and keep at least two physical cores available to each lane.
    struct PerformancePool {
        struct Logical {
            unsigned long id;
            unsigned      group, core;
        };
        std::vector<unsigned long> ids;
        size_t                     split{};
        static PerformancePool     from(std::vector<Logical> cores);
    };

    // One persistent execution lane. Only the scheduler can submit a slice;
    // completion publishes the entire register bank before host dispatch.
    class GuestWorker {
        enum class Phase { idle, run, quit };
        std::atomic<Phase> phase{Phase::idle};
        nldyn::State*      state{};
        uint64_t           remaining{}, withheld{};
        bool               switched{};
        bool               allowEarlyReturn = true, requested = false;
        int                event{};
        using Clock = std::chrono::steady_clock;
        Clock::time_point began{}, ended{};
        void              loop();

    public:
        nldyn::Cpu* const cpu;

    private:
        std::thread executor;

    public:
        explicit GuestWorker(nldyn::Cpu* lane, const PerformancePool& pool = {});
        ~GuestWorker();
        bool executingHere() const { return executor.get_id() == std::this_thread::get_id(); }
        bool busy() const { return phase.load(std::memory_order_acquire) == Phase::run; }
        void start(nldyn::State& regs, uint64_t budget, bool reset);
        void requestYield();
        int  finish(
            uint64_t&         budget,
            Clock::time_point mainStart,
            Clock::time_point mainEnd,
            Clock::duration&  overlap,
            bool              rendezvous = false
        );
    };
} // namespace apk

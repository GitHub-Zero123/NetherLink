#pragma once
#include "../cpu_api.hpp"
#include <atomic>
#include <chrono>
#include <thread>

namespace apk {
    // One persistent execution lane. Only the scheduler can submit a slice;
    // completion publishes the entire register bank before host dispatch.
    class GuestWorker {
        enum class Phase { idle, run, quit };
        std::atomic<Phase> phase{Phase::idle};
        nldyn::State*      state{};
        uint64_t           remaining{}, withheld{};
        bool               switched{};
        bool               allowEarlyReturn = true;
        int                event{};
        using Clock = std::chrono::steady_clock;
        Clock::time_point began{}, ended{};
        void              loop();

    public:
        nldyn::Cpu* const cpu;

    private:
        std::thread executor;

    public:
        explicit GuestWorker(nldyn::Cpu* lane);
        ~GuestWorker();
        bool executingHere() const { return executor.get_id() == std::this_thread::get_id(); }
        bool busy() const { return phase.load(std::memory_order_acquire) == Phase::run; }
        void start(nldyn::State& regs, uint64_t budget, bool reset);
        int  finish(
            uint64_t&         budget,
            Clock::time_point mainStart,
            Clock::time_point mainEnd,
            Clock::duration&  overlap,
            bool              rendezvous = false
        );
    };
} // namespace apk

#include "guest_worker.hpp"
#include <algorithm>
#include <windows.h>

namespace apk {
    GuestWorker::GuestWorker(nldyn::Cpu* lane) : cpu(lane), executor(&GuestWorker::loop, this) {
        // Inherit the foreground's performance-core pool, not a single
        // processor. Failure leaves placement to the OS.
        ULONG ids[64], count{};
        if (GetThreadSelectedCpuSets(GetCurrentThread(), ids, 64, &count) && count > 1)
            SetThreadSelectedCpuSets(executor.native_handle(), ids, count);
    }
    GuestWorker::~GuestWorker() {
        phase.store(Phase::quit, std::memory_order_release);
        phase.notify_one();
        executor.join();
    }

    void GuestWorker::start(nldyn::State& regs, uint64_t budget, bool reset) {
        state = &regs;
        // A wakeup which lost the race gets one non-preemptible retry,
        // not the entire remaining slice. Carry unissued cycles forward.
        constexpr uint64_t retryLimit = 32000;
        remaining                     = allowEarlyReturn ? budget : std::min(budget, retryLimit);
        withheld                      = budget - remaining;
        switched                      = reset;
        phase.store(Phase::run, std::memory_order_release);
        phase.notify_one();
    }

    int GuestWorker::finish(
        uint64_t&         budget,
        Clock::time_point mainStart,
        Clock::time_point mainEnd,
        Clock::duration&  overlap,
        bool              rendezvous
    ) {
        // The foreground can hit a host trap before the worker uses its
        // budget. Stop only at a JIT boundary, without cancelling the guest.
        const bool requested = rendezvous && allowEarlyReturn && busy();
        if (requested) nldyn::nl_dyn_slice_yield(cpu, true);
        for (unsigned i = 0; i < 256 && phase.load(std::memory_order_acquire) == Phase::run; ++i) YieldProcessor();
        phase.wait(Phase::run, std::memory_order_acquire);
        // A late request can land after Run exchanged its halt bits. Do not
        // let it leak into the next job or clear any other halt reason.
        if (requested) nldyn::nl_dyn_slice_yield(cpu, false);
        const auto unused = remaining + withheld;
        // Even a yield posted before Run starts must count as a missed turn.
        allowEarlyReturn  = !rendezvous || event != 0 || unused < budget;
        budget            = unused;
        overlap          += std::max(Clock::duration::zero(), std::min(ended, mainEnd) - std::max(began, mainStart));
        return event;
    }

    void GuestWorker::loop() {
        THREAD_POWER_THROTTLING_STATE qos{
            THREAD_POWER_THROTTLING_CURRENT_VERSION,
            THREAD_POWER_THROTTLING_EXECUTION_SPEED,
            0
        };
        SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &qos, sizeof(qos));
        for (;;) {
            phase.wait(Phase::idle, std::memory_order_acquire);
            if (phase.load(std::memory_order_acquire) == Phase::quit) return;
            began = Clock::now();
            event = nldyn::nl_dyn_run(cpu, state, &remaining, switched);
            ended = Clock::now();
            phase.store(Phase::idle, std::memory_order_release);
            phase.notify_one();
            for (unsigned i = 0; i < 256 && phase.load(std::memory_order_acquire) == Phase::idle; ++i) YieldProcessor();
        }
    }
} // namespace apk

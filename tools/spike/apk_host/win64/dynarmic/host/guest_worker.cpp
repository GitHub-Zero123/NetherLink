#include "guest_worker.hpp"
#include <algorithm>
#include <tuple>
#include <windows.h>

namespace apk {
    // Briefly spin across short host calls; park on the atomic for longer
    // gaps so the worker doesn't poll while the guest is idle.
    static constexpr unsigned spinLimit = 1536;
    PerformancePool           PerformancePool::from(std::vector<Logical> cores) {
        std::sort(cores.begin(), cores.end(), [](const Logical& a, const Logical& b) {
            return std::tie(a.group, a.core, a.id) < std::tie(b.group, b.core, b.id);
        });
        PerformancePool     pool;
        std::vector<size_t> starts;
        for (size_t i = 0; i < cores.size(); ++i) {
            if (!i || cores[i].group != cores[i - 1].group || cores[i].core != cores[i - 1].core) starts.push_back(i);
            pool.ids.push_back(cores[i].id);
        }
        if (starts.size() >= 4) pool.split = starts[(starts.size() + 1) / 2];
        return pool;
    }

    GuestWorker::GuestWorker(nldyn::Cpu* lane, const PerformancePool& pool)
    : cpu(lane),
      executor(&GuestWorker::loop, this) {
        // Only partition a pool selected by this host, never an explicit
        // CPU-set policy or a set changed by the user during loading.
        ULONG ids[64], count{};
        if (!GetThreadSelectedCpuSets(GetCurrentThread(), ids, 64, &count) || count < 2) return;
        const auto split = ULONG(pool.split);
        if (split >= 2 && split + 2 <= count && pool.ids.size() == count
            && std::is_permutation(pool.ids.begin(), pool.ids.end(), ids)
            && SetThreadSelectedCpuSets(executor.native_handle(), pool.ids.data() + split, count - split)
            && SetThreadSelectedCpuSets(GetCurrentThread(), pool.ids.data(), split))
            return;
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

    // Signal all active workers before waiting for any one of them.
    void GuestWorker::requestYield() {
        if (!requested && allowEarlyReturn && busy()) {
            nldyn::nl_dyn_slice_yield(cpu, true);
            requested = true;
        }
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
        if (rendezvous) requestYield();
        for (unsigned i = 0; i < spinLimit && phase.load(std::memory_order_acquire) == Phase::run; ++i)
            YieldProcessor();
        phase.wait(Phase::run, std::memory_order_acquire);
        // A late request can land after Run exchanged its halt bits. Do not
        // let it leak into the next job or clear any other halt reason.
        if (requested) {
            nldyn::nl_dyn_slice_yield(cpu, false);
            requested = false;
        }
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
            for (unsigned i = 0; i < spinLimit && phase.load(std::memory_order_acquire) == Phase::idle; ++i)
                YieldProcessor();
        }
    }
} // namespace apk

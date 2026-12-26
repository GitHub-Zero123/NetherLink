#pragma once
#include "../guest_ops.hpp"
#include "thread_queries.hpp"
#include <array>
#include <cstddef>

namespace nldyn {
    struct Cpu;
    inline constexpr unsigned maxLanes = 3;
    // Optional, per-CPU callback. The old bridge layout and exported functions stay compatible.
    enum class FastResult : uint32_t { defer, handled, reschedule, failed };
    using FastCall                = FastResult (*)(void*, uint32_t, const uint64_t*, uint64_t*) noexcept;
    constexpr int rescheduleEvent = 4;

    // Flat C ABI shared by the two hosts. Never serialize JIT pointers.
    struct State {
        std::array<uint64_t, 31>                x;
        uint64_t                                sp, pc, tls;
        std::array<std::array<uint64_t, 2>, 32> v;
        uint32_t                                pstate, fpcr, fpsr, reserved;
    };
    static_assert(sizeof(State) == 800);

#ifdef nl_guest_dynarmic_EXPORTS
#define NL_DYN __declspec(dllexport)
#else
#define NL_DYN __declspec(dllimport)
#endif
    extern "C" {
    NL_DYN Cpu* nl_dyn_create(guest::Bridge*, uint64_t, const wchar_t*) noexcept;
    // Compile immutable snapshots in parallel, independent of guest execution lanes.
    NL_DYN Cpu* nl_dyn_create_with_workers(guest::Bridge*, uint64_t, const wchar_t*, unsigned) noexcept;
    NL_DYN void nl_dyn_set_fast_call(Cpu*, void*, FastCall);
    // Opt in to queryNames at queryBase. Bind between runs, and keep queries
    // alive and unchanged through every Run of this state until rebinding.
    NL_DYN void nl_dyn_bind_queries(Cpu*, const State*, const ThreadQueries*);
    // Per-slot diagnostics default to on for existing bridge clients.
    // Set on the owner between runs; aggregate JIT statistics are independent.
    NL_DYN void nl_dyn_count_imports(Cpu*, bool);
    NL_DYN void nl_dyn_realtime(Cpu*);
    // Borrowed second lane; destroyed with its owner. Create and mutate maps/code
    // only at a rendezvous. Use a distinct State and callback context per lane.
    NL_DYN Cpu* nl_dyn_peer(Cpu* owner);
    // Lane zero is the owner. Attach lanes 1 and 2 in order at a rendezvous.
    NL_DYN Cpu*        nl_dyn_peer_at(Cpu* owner, unsigned lane);
    NL_DYN void        nl_dyn_destroy(Cpu*);
    NL_DYN const char* nl_dyn_error(Cpu*);
    NL_DYN void        nl_dyn_stop(Cpu*);
    // Request a scheduler return at the next safe block edge. Reset only
    // after the worker has published its result, never during Run.
    NL_DYN void   nl_dyn_slice_yield(Cpu*, bool request);
    NL_DYN int    nl_dyn_run(Cpu*, State*, uint64_t*, bool);
    NL_DYN int    nl_dyn_map(Cpu*, uint64_t, size_t, unsigned, int);
    NL_DYN size_t nl_dyn_regions(Cpu*, uint64_t*, size_t);
    NL_DYN int    nl_dyn_copy(Cpu*, uint64_t, void*, size_t, bool);
    NL_DYN int    nl_dyn_register(Cpu*, const char*, uint64_t, size_t);
    // Optional pre-execution warm-up. No pointers or machine code in a seed.
    struct TraceRequest {
        uint64_t pc;
        uint32_t fpcr;
        uint32_t preferred; // one-based conditional index, zero for default layout
    };
    struct PrimeStats {
        uint64_t submitted{}, restored{}, compiled{}, guided{}, pending{};
    };
    NL_DYN int nl_dyn_prime(Cpu*, const TraceRequest*, size_t, PrimeStats*);
    // Local instruction count, only from the lane owner between Run calls.
    // Unlike nl_dyn_counters this never observes concurrently running peers.
    NL_DYN uint64_t nl_dyn_lane_ticks(const Cpu*);
    // No persistent-cache flush: safe to sample at frame boundaries.
    NL_DYN void nl_dyn_counters(Cpu*, uint64_t* out);
    NL_DYN int  nl_dyn_stats(Cpu*, uint64_t*);
    }
#undef NL_DYN
} // namespace nldyn

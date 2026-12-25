#pragma once
#include "../guest_ops.hpp"
#include <array>
#include <cstddef>

namespace nldyn {
    struct Cpu;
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
    NL_DYN void nl_dyn_set_fast_call(Cpu*, void*, FastCall);
    // Per-slot diagnostics default to on for existing bridge clients.
    // Set on the owner between runs; aggregate JIT statistics are independent.
    NL_DYN void nl_dyn_count_imports(Cpu*, bool);
    NL_DYN void nl_dyn_realtime(Cpu*);
    // Borrowed second lane; destroyed with its owner. Create and mutate maps/code
    // only at a rendezvous. Use a distinct State and callback context per lane.
    NL_DYN Cpu*        nl_dyn_peer(Cpu* owner);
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
    // No persistent-cache flush: safe to sample at frame boundaries.
    NL_DYN void nl_dyn_counters(Cpu*, uint64_t* out);
    NL_DYN int  nl_dyn_stats(Cpu*, uint64_t*);
    }
#undef NL_DYN
} // namespace nldyn

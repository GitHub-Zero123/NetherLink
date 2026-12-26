#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace nldyn {
    // The native host reserves these slots before creating its JNI tables.
    // Other clients leave the lane unbound and always take the SVC callback.
    inline constexpr uint64_t   queryBase = 0x100000;
    inline constexpr std::array queryNames{"pthread_self", "pthread_getspecific", "gettid", "__errno"};
    inline constexpr uint64_t weakLockPc = queryBase + queryNames.size() * 8;
    struct ThreadQueries {
        uint64_t                 id{}, error{};
        std::array<uint64_t, 64> local{};
    };

    // Only the first word is the architectural TPIDR_EL0. The shared
    // emitter loads this link from the *executing* CPU, never from a snapshot.
    struct LaneTls {
        uint64_t             tpidr{};
        const ThreadQueries* active{};
        bool                 weakLock{};
    };
    static_assert(std::is_standard_layout_v<LaneTls> && offsetof(LaneTls, tpidr) == 0);
    static_assert(std::is_standard_layout_v<ThreadQueries>);
} // namespace nldyn

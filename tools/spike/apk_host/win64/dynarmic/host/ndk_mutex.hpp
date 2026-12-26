#pragma once
#include "../cpu_api.hpp"
#include <cstdint>
#include <string_view>

namespace apk {
    // The state word is private libc++ ABI, not a portable pthread layout.
    // Only the audited arm64-v8a libc++_shared.so may use this adapter.
    struct NdkReaders {
        static constexpr std::string_view imageId = "4397241b4bd20a8e579bfb41d21107857e12985f6a01ca0c2a5f83380d1270b4";
        static constexpr uint64_t         stateOffset = 0x88;
        static constexpr uint32_t         maxReaders  = 0x7fffffff;
        uint64_t                          lock{}, unlock{};

        // Called only while holding the guest mutex slot for the entire
        // operation. No wakeup can be needed on either accepted transition.
        static bool adjust(nldyn::Cpu* cpu, uint64_t object, bool release) noexcept {
            if (!object || object % 8 || object > UINT64_MAX - stateOffset - sizeof(uint32_t)) return false;
            const auto address = object + stateOffset;
            uint32_t   state{};
            if (nldyn::nl_dyn_copy(cpu, address, &state, sizeof state, false)) return false;
            // High bit: writer. Full -> full-1 needs a condition notification.
            if (state >= maxReaders || (release && !state)) return false;
            state = release ? state - 1 : state + 1;
            return !nldyn::nl_dyn_copy(cpu, address, &state, sizeof state, true);
        }
    };
} // namespace apk

#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace nldyn {
    // A compiler's outlined fetch-add often saves the addend before
    // overwriting the argument register with the old value.
    struct AtomicAdd {
        unsigned address, oldValue, addend, sum, status;
        bool     wide, saveAddend;

        static std::optional<AtomicAdd> match(std::span<const std::optional<uint32_t>> words, std::size_t count) {
            if ((count != 4 && count != 5) || words.size() < count) return {};
            const bool save  = count == 5;
            const auto load  = words[save].value_or(0);
            const auto add   = words[save + 1].value_or(0);
            const auto store = words[save + 2].value_or(0);
            const auto retry = words[save + 3].value_or(0);
            const bool wide  = (load >> 30) == 3;
            // LD[A]XR; ADD (no shift/flags); ST[L]XR; CBNZ Wstatus, #-12.
            if ((load & 0xffff7c00u) != (wide ? 0xc85f7c00u : 0x885f7c00u)
                || (add & 0xffe0fc00u) != (wide ? 0x8b000000u : 0x0b000000u)
                || (store & 0xffe07c00u) != (wide ? 0xc8007c00u : 0x88007c00u))
                return {};
            const unsigned address = (load >> 5) & 31, oldValue = load & 31;
            const unsigned addend = (add >> 16) & 31, sum = add & 31, status = (store >> 16) & 31;
            if ((add >> 5 & 31) != oldValue || (store >> 5 & 31) != address || (store & 31) != sum
                || retry != (0x35ffffa0u | status))
                return {};
            // Reject SP, ZR and all aliases, including operands needed on a retry.
            uint32_t used = 1u << 31;
            for (unsigned r : {address, oldValue, addend, sum, status}) {
                if (used & (1u << r)) return {};
                used |= 1u << r;
            }
            if (save && words[0] != ((wide ? 0xaa0003e0u : 0x2a0003e0u) | (oldValue << 16) | addend)) return {};
            return AtomicAdd{address, oldValue, addend, sum, status, wide, save};
        }
    };
} // namespace nldyn

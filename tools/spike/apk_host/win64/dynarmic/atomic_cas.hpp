#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace nldyn {
    // Outlined strong compare/exchange. The translated prefix ends at B.NE;
    // the success-only continuation consumes the next two snapshot words.
    struct AtomicCas {
        unsigned address, observed, expected, desired, status;
        bool     wide, saveExpected;

        static std::optional<AtomicCas> match(std::span<const std::optional<uint32_t>> words, std::size_t prefix) {
            if ((prefix != 3 && prefix != 4) || words.size() < prefix + 2) return {};
            const bool save  = prefix == 4;
            const auto load  = words[prefix - 3].value_or(0);
            const auto cmp   = words[prefix - 2].value_or(0);
            const auto store = words[prefix].value_or(0);
            const bool wide  = (load >> 30) == 3;
            // LD[A]XR; CMP (unshifted); B.NE +12; ST[L]XR; CBNZ Wstatus, -16.
            if ((load & 0xffff7c00u) != (wide ? 0xc85f7c00u : 0x885f7c00u)
                || (cmp & 0xffe0fc1fu) != (wide ? 0xeb00001fu : 0x6b00001fu) || words[prefix - 1] != 0x54000061u
                || (store & 0xffe07c00u) != (wide ? 0xc8007c00u : 0x88007c00u))
                return {};
            const unsigned address = (load >> 5) & 31, observed = load & 31, expected = (cmp >> 16) & 31;
            const unsigned desired = store & 31, status = (store >> 16) & 31;
            if (((cmp >> 5) & 31) != observed || ((store >> 5) & 31) != address
                || words[prefix + 1] != (0x35ffff80u | status))
                return {};
            uint32_t used = 1u << 31;
            for (unsigned reg : {address, observed, expected, desired, status}) {
                if (used & (1u << reg)) return {};
                used |= 1u << reg;
            }
            if (save && words[0] != ((wide ? 0xaa0003e0u : 0x2a0003e0u) | (observed << 16) | expected)) return {};
            return AtomicCas{address, observed, expected, desired, status, wide, save};
        }
    };
} // namespace nldyn

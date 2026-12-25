#pragma once
#include "apk.hpp"
#include <algorithm>
#include <optional>

// Anonymous AArch64 mappings only. A multi-GiB PROT_NONE reservation does not
// allocate backing pages until a subrange is committed. All ranges are half-open.
namespace apk {
    class Mappings {
        struct Range {
            Addr                    lo, hi;
            std::optional<unsigned> mode;
        };
        std::vector<Range> ranges;

    public:
        static constexpr Addr low = 1ull << 36, high = 1ull << 47, limit = 256ull << 20;
        template <class Change>
        Addr apply(string_view name, Addr addr, Addr size, Addr prot, Addr flags, Change change) {
            bool create = name == "mmap", discard = name == "munmap", advice = name == "madvise";
            if (!size || size > high - low || size % 4096) throw std::runtime_error("bad mapping length");
            if (create) {
                if ((flags & ~0x4010ull) != 0x22) throw std::runtime_error("unsupported mmap flags");
                if (!(flags & 16)) {
                    addr &= ~4095ull;
                    if (addr < low || addr > high - size
                        || std::any_of(ranges.begin(), ranges.end(), [&](const Range& r) {
                               return r.lo < addr + size && addr < r.hi;
                           })) {
                        addr = low;
                        for (auto& r : ranges) {
                            if (addr + size <= r.lo) break;
                            addr = r.hi;
                        }
                    }
                }
            }
            if (addr < low || addr > high - size || addr % 4096) throw std::runtime_error("bad guest map address");
            Addr last = addr + size, covered = 0, committed = 0;
            if (!advice && !discard && prot > 7) throw std::runtime_error("bad protection");
            if (advice && prot > 4 && prot != 14 && prot != 15) throw std::runtime_error("unsupported madvise");
            std::vector<Range> next, overlap;
            for (auto r : ranges) {
                if (r.mode) committed += r.hi - r.lo;
                if (last <= r.lo || r.hi <= addr) {
                    next.push_back(r);
                    continue;
                }
                if (r.lo < addr) next.push_back({r.lo, addr, r.mode});
                if (last < r.hi) next.push_back({last, r.hi, r.mode});
                r.lo = std::max(r.lo, addr);
                r.hi = std::min(r.hi, last);
                overlap.push_back(r);
                covered += r.hi - r.lo;
                if (r.mode && (create || discard)) committed -= r.hi - r.lo;
                if (!r.mode && !create && !discard && !advice && prot) committed += r.hi - r.lo;
            }
            if (!create && covered != size) throw std::runtime_error("unreserved guest memory");
            if (create && prot) committed += size;
            if (committed > limit) throw std::runtime_error("mapping commit limit");
            for (auto r : overlap) {
                auto length = r.hi - r.lo;
                if (discard || create) {
                    if (r.mode) change(r.lo, length, 0, 1);
                    continue;
                }
                if (advice) {
                    if (prot == 4 && r.mode) {
                        change(r.lo, length, 0, 1);
                        change(r.lo, length, *r.mode, 0);
                    }
                } else if (prot || r.mode) {
                    change(r.lo, length, unsigned(prot), r.mode ? 2 : 0);
                    r.mode = unsigned(prot);
                }
                next.push_back(r);
            }
            if (create) {
                Range r{addr, last, std::nullopt};
                if (prot) {
                    change(addr, size, unsigned(prot), 0);
                    r.mode = unsigned(prot);
                }
                next.push_back(r);
            }
            std::sort(next.begin(), next.end(), [](const Range& a, const Range& b) { return a.lo < b.lo; });
            ranges.swap(next);
            return create ? addr : 0;
        }
    };
} // namespace apk

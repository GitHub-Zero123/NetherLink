#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace guest {
    enum class Operation : uint32_t {
        fallback,
        copy,
        fill,
        compare,
        find,
        length,
        strings,
        prefix,
        allocate,
        release,
        lock,
        unlock,
        checked_length,
        checked_copy,
        checked_fill,
        scale_float,
        remainder_float,
        sincos_float,
        atan2_float,
        sin_float,
        cos_float,
        asin_float,
        acos_float,
        tan_float,
        atan_float,
        pow_float,
        exp_float,
        exp2_float,
        remainder_double,
        parse_double,
        string_copy,
        padded_copy,
        last_char,
        ndk_weak_lock
    };

    struct Slot {
        Operation op;
        uint32_t  reserved;
        uint64_t  calls;
    };

    struct Bridge {
        uint64_t base;
        uint64_t count;
        Slot*    slots;
        void (*fallback)(uint32_t);
        uint64_t (*unary)(uint32_t, uint64_t);
    };

    inline int order(int n) { return (n > 0) - (n < 0); }

    // Each CPU checks the guest addresses; no host pointer crosses the ABI.
    template <class Memory>
    bool
    transfer(Memory& memory, Operation op, uint64_t a, uint64_t b, uint64_t c, uint64_t capacity, uint64_t& result) {
        // Bounds failures use the same error path as the pure Python adapter.
        if (op == Operation::checked_copy || op == Operation::checked_fill) {
            if (c > capacity) return false;
            op = op == Operation::checked_copy ? Operation::copy : Operation::fill;
        }
        unsigned char left[4096], right[4096];
        const bool    length = op == Operation::length || op == Operation::checked_length;
        if (length || op == Operation::strings || op == Operation::prefix) {
            const auto limit = op == Operation::prefix ? c : (op == Operation::checked_length ? b : UINT64_MAX);
            for (uint64_t offset = 0; offset < 4096;) {
                if (offset == limit) {
                    if (length) return false;
                    result = 0;
                    return true;
                }
                // Stop at page boundaries: even a single-byte C string may
                // end exactly at the last accessible byte of an ELF segment.
                auto size = std::min<uint64_t>({128, limit - offset, 4096 - ((a + offset) & 4095)});
                if (!length) {
                    size = std::min<uint64_t>(size, 4096 - ((b + offset) & 4095));
                    if (!memory.read(b + offset, right, size)) return false;
                }
                if (!memory.read(a + offset, left, size)) return false;
                for (uint64_t i = 0; i < size; ++i) {
                    if (!length && left[i] != right[i]) {
                        result = left[i] < right[i] ? UINT64_MAX : 1;
                        return true;
                    }
                    if (!left[i]) {
                        result = length ? offset + i : 0;
                        return true;
                    }
                }
                offset += size;
            }
            return false;
        }

        if (c > sizeof(left)) return false;
        result = a;
        if (!c) {
            if (op == Operation::compare || op == Operation::find) result = 0;
            return true;
        }
        if (op == Operation::copy || op == Operation::fill) {
            if (op == Operation::fill) {
                std::memset(left, static_cast<int>(b & 255), c);
            } else if (!memory.read(b, left, c)) {
                return false;
            }
            return memory.write(a, left, c);
        }
        if (!memory.read(a, left, c)) return false;
        if (op == Operation::find) {
            const auto* p = static_cast<unsigned char*>(std::memchr(left, static_cast<int>(b & 255), c));
            result        = p ? a + (p - left) : 0;
            return true;
        }
        if (op == Operation::compare && memory.read(b, right, c)) {
            result = order(std::memcmp(left, right, c));
            return true;
        }
        return false;
    }
} // namespace guest

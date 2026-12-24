// Hot guest libc calls. Never dereference a guest address as a host pointer.
#include <unicorn/unicorn.h>
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace {
    enum class Operation : uint32_t { fallback, copy, fill, compare, find, length, strings, prefix, allocate, release };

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
        uint64_t (*heap)(uint32_t, uint64_t);
    };

    int order(int n) { return (n > 0) - (n < 0); }

    // Only short transfers fit this path. Larger buffers and exceptional cases
    // are left to the ordinary host implementation with its detailed diagnostics.
    bool execute(uc_engine* cpu, Operation op, uint64_t& result) {
        uint64_t a{}, b{}, c{};
        if (uc_reg_read(cpu, UC_ARM64_REG_X0, &a) != UC_ERR_OK || uc_reg_read(cpu, UC_ARM64_REG_X1, &b) != UC_ERR_OK
            || uc_reg_read(cpu, UC_ARM64_REG_X2, &c) != UC_ERR_OK)
            return false;

        unsigned char left[4096], right[4096];
        if (op == Operation::length || op == Operation::strings || op == Operation::prefix) {
            const auto limit = op == Operation::prefix ? c : UINT64_MAX;
            for (uint64_t offset = 0; offset < 4096;) {
                if (offset == limit) {
                    result = 0;
                    return true;
                }
                // Stop at page boundaries: even a single-byte C string may
                // end exactly at the last accessible byte of an ELF segment.
                auto size = std::min<uint64_t>({128, limit - offset, 4096 - ((a + offset) & 4095)});
                if (op != Operation::length) {
                    size = std::min<uint64_t>(size, 4096 - ((b + offset) & 4095));
                    if (uc_mem_read(cpu, b + offset, right, size) != UC_ERR_OK) return false;
                }
                if (uc_mem_read(cpu, a + offset, left, size) != UC_ERR_OK) return false;
                for (uint64_t i = 0; i < size; ++i) {
                    if (op != Operation::length && left[i] != right[i]) {
                        result = left[i] < right[i] ? UINT64_MAX : 1;
                        return true;
                    }
                    if (!left[i]) {
                        result = op == Operation::length ? offset + i : 0;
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
            } else if (uc_mem_read(cpu, b, left, c) != UC_ERR_OK) {
                return false;
            }
            return uc_mem_write(cpu, a, left, c) == UC_ERR_OK;
        }
        if (uc_mem_read(cpu, a, left, c) != UC_ERR_OK) return false;
        if (op == Operation::find) {
            const auto* p = static_cast<unsigned char*>(std::memchr(left, static_cast<int>(b & 255), c));
            result        = p ? a + (p - left) : 0;
            return true;
        }
        if (op == Operation::compare && uc_mem_read(cpu, b, right, c) == UC_ERR_OK) {
            result = order(std::memcmp(left, right, c));
            return true;
        }
        return false;
    }

    void interrupt(uc_engine* cpu, uint32_t number, void* data) {
        auto&    bridge = *static_cast<Bridge*>(data);
        uint64_t pc{}, result{};
        if (number == 2 && uc_reg_read(cpu, UC_ARM64_REG_PC, &pc) == UC_ERR_OK) {
            const uint64_t offset = pc - 4 - bridge.base;
            if (offset % 8 == 0 && offset / 8 < bridge.count) {
                auto& slot = bridge.slots[offset / 8];
                if (slot.op == Operation::allocate || slot.op == Operation::release) {
                    uint64_t x0{};
                    if (uc_reg_read(cpu, UC_ARM64_REG_X0, &x0) == UC_ERR_OK) {
                        // Keep a single allocator. Only the ABI marshalling is native.
                        result = bridge.heap(static_cast<uint32_t>(slot.op), x0);
                        ++slot.calls;
                        uc_reg_write(cpu, UC_ARM64_REG_X0, &result);
                        return;
                    }
                } else if (slot.op != Operation::fallback && execute(cpu, slot.op, result)) {
                    ++slot.calls;
                    uc_reg_write(cpu, UC_ARM64_REG_X0, &result);
                    return;
                }
            }
        }
        bridge.fallback(number);
    }
} // namespace

extern "C" __declspec(dllexport) uc_err nl_libc_attach_v1(uc_engine* cpu, Bridge* bridge, uc_hook* hook) {
    return uc_hook_add(cpu, hook, UC_HOOK_INTR, reinterpret_cast<void*>(&interrupt), bridge, 1, 0);
}

extern "C" __declspec(dllexport) uc_err nl_libc_detach(uc_engine* cpu, uc_hook hook) { return uc_hook_del(cpu, hook); }

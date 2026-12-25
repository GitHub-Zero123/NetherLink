// Hot guest libc calls. Never dereference a guest address as a host pointer.
#include <unicorn/unicorn.h>
#include "guest_ops.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {
    using namespace guest;

    // Optional throughput mode. AArch64 instructions are four bytes; yield
    // before the next block rather than instrumenting every instruction.
    void onBlock(uc_engine* cpu, uint64_t, uint32_t size, void* data) {
        auto& remaining = *static_cast<int64_t*>(data);
        if (remaining <= 0 || !size || size == UINT32_MAX) {
            uc_emu_stop(cpu);
            return;
        }
        remaining -= size / 4;
    }

    struct Memory {
        uc_engine* cpu;
        bool       read(uint64_t p, void* out, size_t n) { return uc_mem_read(cpu, p, out, n) == UC_ERR_OK; }
        bool       write(uint64_t p, const void* in, size_t n) { return uc_mem_write(cpu, p, in, n) == UC_ERR_OK; }
    };

    // Only short transfers fit this path. Larger buffers and exceptional cases
    // are left to the ordinary host implementation with its detailed diagnostics.
    bool execute(uc_engine* cpu, Operation op, uint64_t& result) {
        if (op == Operation::scale_float) {
            // ldexpf(float, int): AAPCS64 uses S0 and W0, not S0 and S1.
            float   value{};
            int32_t exponent{};
            if (uc_reg_read(cpu, UC_ARM64_REG_S0, &value) != UC_ERR_OK
                || uc_reg_read(cpu, UC_ARM64_REG_W0, &exponent) != UC_ERR_OK)
                return false;
            value = std::ldexp(value, exponent);
            if (!std::isfinite(value)) return false;
            result = 0;
            return uc_reg_write(cpu, UC_ARM64_REG_S0, &value) == UC_ERR_OK;
        }
        uint64_t a{}, b{}, c{};
        if (uc_reg_read(cpu, UC_ARM64_REG_X0, &a) != UC_ERR_OK || uc_reg_read(cpu, UC_ARM64_REG_X1, &b) != UC_ERR_OK
            || uc_reg_read(cpu, UC_ARM64_REG_X2, &c) != UC_ERR_OK)
            return false;

        uint64_t capacity{};
        if ((op == Operation::checked_copy || op == Operation::checked_fill)
            && uc_reg_read(cpu, UC_ARM64_REG_X3, &capacity) != UC_ERR_OK)
            return false;
        Memory memory{cpu};
        return transfer(memory, op, a, b, c, capacity, result);
    }

    void interrupt(uc_engine* cpu, uint32_t number, void* data) {
        auto&    bridge = *static_cast<Bridge*>(data);
        uint64_t pc{}, result{};
        if (number == 2 && uc_reg_read(cpu, UC_ARM64_REG_PC, &pc) == UC_ERR_OK) {
            const uint64_t offset = pc - 4 - bridge.base;
            if (offset % 8 == 0 && offset / 8 < bridge.count) {
                auto& slot = bridge.slots[offset / 8];
                if (slot.op >= Operation::allocate && slot.op <= Operation::unlock) {
                    uint64_t x0{};
                    if (uc_reg_read(cpu, UC_ARM64_REG_X0, &x0) == UC_ERR_OK) {
                        // Keep the same heap and lock state. Only argument marshalling is native.
                        result = bridge.unary(static_cast<uint32_t>(slot.op), x0);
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

extern "C" __declspec(dllexport) uc_err nl_libc_attach_budget(uc_engine* cpu, int64_t* budget, uc_hook* hook) {
    return uc_hook_add(cpu, hook, UC_HOOK_BLOCK, reinterpret_cast<void*>(&onBlock), budget, 1, 0);
}

extern "C" __declspec(dllexport) uint32_t nl_libc_max_operation() {
    return static_cast<uint32_t>(Operation::scale_float);
}

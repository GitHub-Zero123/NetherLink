#pragma once
#include <array>
#include <format>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace apk {
    // Host imports are serialized across guest execution lanes. Keep the common uncontended
    // lock/unlock pair allocation-free. At most 32 guest threads can wait.
    class GuestMutexes {
        struct Entry {
            uint64_t address{};
            unsigned owner{}, depth{};
            uint32_t waiters{};
            bool     idle() const { return !depth && !waiters; }
        };
        std::array<Entry, 512>              slots{};
        std::unordered_map<uint64_t, Entry> overflow;
        Entry&                              lookup(uint64_t addr) {
            auto& slot = slots[((addr >> 3) ^ (addr >> 12)) % slots.size()];
            if (slot.address == addr) return slot;
            if (!overflow.empty()) {
                auto it = overflow.find(addr);
                if (it != overflow.end()) return it->second;
            }
            if (slot.idle()) {
                slot.address = addr;
                return slot;
            }
            return overflow.try_emplace(addr, Entry{addr}).first->second;
        }

    public:
        bool acquire(uint64_t addr, unsigned thread, bool queue = false) {
            auto& e = lookup(addr);
            if (e.depth && e.owner != thread) {
                if (queue) e.waiters |= uint32_t{1} << thread;
                return false;
            }
            e.owner = thread;
            ++e.depth;
            return true;
        }
        std::optional<unsigned> release(uint64_t addr, unsigned thread) {
            auto& e = lookup(addr);
            if (!e.depth || e.owner != thread)
                throw std::runtime_error(
                    std::format("guest mutex {:#x}: release by {}, owner {} depth {}", addr, thread, e.owner, e.depth)
                );
            if (--e.depth) return {};
            std::optional<unsigned> wake;
            if (e.waiters) {
                wake       = std::countr_zero(e.waiters);
                e.waiters &= e.waiters - 1;
            }
            if (!overflow.empty() && e.idle()) overflow.erase(addr);
            return wake;
        }
    };
} // namespace apk

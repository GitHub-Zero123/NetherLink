#pragma once
#include <array>
#include <atomic>
#include <format>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace apk {
    // Only the scheduler changes the overflow table and waiter sets, with
    // all lanes stopped. During Run a lane may update one primary slot.
    class GuestMutexes {
        struct Entry {
            uint64_t address{};
            unsigned owner{}, depth{};
            uint32_t waiters{};
            bool     idle() const { return !depth && !waiters; }
        };
        struct alignas(64) Slot {
            std::atomic_flag guard{};
            Entry            entry{};
        };
        std::array<Slot, 512>               slots{};
        std::unordered_map<uint64_t, Entry> overflow;
        Slot& bucket(uint64_t addr) noexcept { return slots[((addr >> 3) ^ (addr >> 12)) % slots.size()]; }

        Entry& lookup(uint64_t addr) {
            auto& slot = bucket(addr).entry;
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
        enum class Result { success, busy, defer };

    private:
        // The guard protects bookkeeping only, never the guest critical section.
        // A failed probe is not EBUSY: replay it at the scheduler rendezvous.
        template <class Action>
        Result probe(uint64_t addr, bool parallel, Action action) noexcept {
            auto& slot = bucket(addr);
            if (parallel && slot.guard.test_and_set(std::memory_order_acquire)) return Result::defer;
            auto result = action(slot.entry);
            if (parallel) slot.guard.clear(std::memory_order_release);
            return result;
        }
        bool canReuse(const Entry& e, uint64_t addr) const noexcept {
            // An overflow entry may outlive the colliding primary owner.
            return e.idle() && (overflow.empty() || !overflow.contains(addr));
        }

    public:
        template <class Action>
        bool whileIdle(uint64_t addr, bool parallel, Action action) noexcept {
            static_assert(noexcept(action()));
            const auto result = probe(addr, parallel, [&](Entry& e) noexcept {
                if (!e.idle() || (e.address != addr && !canReuse(e, addr))) return Result::defer;
                return action() ? Result::success : Result::defer;
            });
            return result == Result::success;
        }

        Result fast(uint64_t addr, unsigned thread, bool unlock, bool parallel) noexcept {
            return probe(addr, parallel, [&](Entry& e) noexcept {
                if (unlock) {
                    if (e.address != addr || !e.depth || e.owner != thread || (e.depth == 1 && e.waiters))
                        return Result::defer;
                    --e.depth;
                    return Result::success;
                }
                if (e.address != addr) {
                    if (!canReuse(e, addr)) return Result::defer;
                    e.address = addr;
                }
                if (e.depth && e.owner != thread) return Result::busy;
                e.owner = thread;
                ++e.depth;
                return Result::success;
            });
        }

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
        // A condition signal makes the thread runnable, not the lock
        // available. A speculative pairing miss must not enqueue a waiter.
        bool reacquire(uint64_t& pending, unsigned thread, bool queue) {
            if (!pending) return true;
            if (!acquire(pending, thread, queue)) return false;
            pending = 0;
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

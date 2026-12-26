// Win64 only. All guest addresses are translated through this instance's mappings.
#include "cpu_api.hpp"
#include <dynarmic/interface/A64/a64.h>
#ifdef NL_COUNTED_TRACES
#include <dynarmic/backend/x64/a64_shared_code_cache.h>
#include <thread>
#endif
#include <dynarmic/interface/A64/shared_code_cache.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <array>
#include <atomic>
#include <intrin.h>
#include <bit>
#include <cmath>
#include <chrono>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <vector>
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace nldyn {
    namespace A64                  = Dynarmic::A64;
    using Addr                     = uint64_t;
    constexpr Addr     page        = 4096;
    constexpr unsigned addressBits = 35;
    constexpr unsigned R = 1, W = 2, X = 4;

    struct Region {
        Addr                       end;
        unsigned                   mode;
        std::shared_ptr<uint8_t[]> bytes;
    };

    // Layout: RW page tags | inaccessible guard | guest bytes | inaccessible guard.
    // The translator folds signed 16-bit displacements, so even an unaligned
    // vector access at either end cannot reach the tags or another mapping.
    class Arena {
        static constexpr Addr limit = 1ull << addressBits;
        static constexpr Addr guard = 65536, tags = limit / page;
        uint8_t*              flags{};
        uint8_t*              data{};
        static DWORD          protection(unsigned mode) {
            if (!(mode & R)) return PAGE_NOACCESS;
            return mode & W ? PAGE_READWRITE : PAGE_READONLY;
        }

    public:
        Arena() {
#ifdef NL_COUNTED_TRACES
            flags =
                static_cast<uint8_t*>(VirtualAlloc(nullptr, tags + guard + limit + guard, MEM_RESERVE, PAGE_NOACCESS));
            if (!flags) return;
            if (!VirtualAlloc(flags, tags, MEM_COMMIT, PAGE_READWRITE)) {
                VirtualFree(flags, 0, MEM_RELEASE);
                flags = nullptr;
                return;
            }
            data = flags + tags + guard;
#endif
        }
        void publish(Addr start, const Region& r) {
            if (start >= limit || r.bytes.get() != data + start) return;
            std::memset(flags + start / page, r.mode == (R | W), (r.end - start) / page);
        }
        Arena(const Arena&)            = delete;
        Arena& operator=(const Arena&) = delete;
        ~Arena() {
            if (flags) VirtualFree(flags, 0, MEM_RELEASE);
        }
        uintptr_t                  base() const { return reinterpret_cast<uintptr_t>(data); }
        std::shared_ptr<uint8_t[]> allocate(Addr start, size_t size, unsigned mode) {
            if (!data || start >= limit || size > limit - start) return std::make_shared<uint8_t[]>(size);
            if (!VirtualAlloc(data + start, size, MEM_COMMIT, protection(mode))) throw std::bad_alloc();
            // The reservation owns these bytes, including after a region splits.
            return std::shared_ptr<uint8_t[]>(std::shared_ptr<uint8_t[]>{}, data + start);
        }
        void update(Addr start, const Region& region, unsigned mode, bool unmap) {
            if (!data || start >= limit || region.bytes.get() != data + start) return;
            DWORD previous;
            if (unmap) {
                if (!VirtualFree(data + start, region.end - start, MEM_DECOMMIT))
                    throw std::runtime_error("cannot decommit guest pages");
            } else if (!VirtualProtect(data + start, region.end - start, protection(mode), &previous))
                throw std::runtime_error("cannot protect guest pages");
        }
        // Loader/debugger transfers run only when all lanes are stopped.
        // Temporarily open only the requested pages, never the whole image.
        template <bool Store>
        void transfer(Addr addr, uint8_t* mapped, uint8_t* buffer, size_t n, unsigned mode) {
            DWORD old{};
            if (data && addr < limit && mapped == data + addr && (!(mode & R) || (Store && !(mode & W)))) {
                if (!VirtualProtect(mapped, n, PAGE_READWRITE, &old))
                    throw std::runtime_error("cannot populate guest pages");
            }
            if constexpr (Store) std::memcpy(mapped, buffer, n);
            else std::memcpy(buffer, mapped, n);
            if (old && !VirtualProtect(mapped, n, old, &old)) throw std::runtime_error("cannot restore guest pages");
        }
    };

    struct AddressSpace {
        Arena                      arena;
        std::map<Addr, Region>     regions;
        std::vector<void*>         pages = std::vector<void*>(arena.base() ? 0 : (1ull << (addressBits - 12)));
        Dynarmic::ExclusiveMonitor monitor{maxLanes};
    };

    // Mappings are frozen while the lanes run. The direct-mapped host pointer
    // cache is mutable even for loads, so it must remain private to each lane.
    class Memory {
        Arena&                  arena;
        std::map<Addr, Region>& regions;
        // The baseline compiler still calls MemoryRead/Write for many scalar loads.
        // Cache complete pages only; never treat readable pages as writable.
        struct CachedPage {
            Addr     base;
            uint8_t* data;
            unsigned mode;
        };
        std::array<CachedPage, 2048> translations{};

        uint8_t* translate(Addr addr, size_t size, unsigned access) {
            auto offset = addr & (page - 1);
            if (size > page - offset) return nullptr;
            auto  base  = addr - offset;
            auto& entry = translations[(base >> 12) % translations.size()];
            if (entry.base != base || !entry.data) {
                auto it = containing(addr);
                if (it == regions.end()) return nullptr;
                entry = {base, it->second.bytes.get() + (base - it->first), it->second.mode};
            }
            return (entry.mode & (access | R)) == (access | R) ? entry.data + offset : nullptr;
        }

        auto containing(Addr p) {
            auto i = regions.upper_bound(p);
            if (i == regions.begin() || (--i)->second.end <= p) return regions.end();
            return i;
        }

        void split(Addr p) {
            auto i = containing(p);
            if (i == regions.end() || i->first == p) return;
            auto& r    = i->second;
            auto  tail = std::shared_ptr<uint8_t[]>(r.bytes, r.bytes.get() + (p - i->first));
            regions.emplace(p, Region{r.end, r.mode, tail});
            r.end = p;
        }

        void publish(Addr start, const Region& r) {
            if (arena.base()) return arena.publish(start, r);
            // Only RW pages use direct loads and stores. All others, including
            // high anonymous mappings, fall back to checked memory callbacks.
            for (Addr p = start; p < r.end && p < (1ull << addressBits); p += page)
                pages[p / page] = r.mode == (R | W)
                                    ? reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(r.bytes.get()) - start)
                                    : nullptr;
        }

    public:
        explicit Memory(AddressSpace& space) : arena(space.arena), regions(space.regions), pages(space.pages) {}
        std::vector<void*>& pages;
        uintptr_t           fastBase() const { return arena.base(); }
        void                invalidate() { translations.fill({}); }
        uint8_t*            atomicTarget(Addr p, size_t n) { return p % n ? nullptr : translate(p, n, R | W); }

        // The persistent-cache verifier may be invoked by either JIT. Do not
        // touch an execution lane's translation cache from its peer.
        std::optional<uint32_t> imageWord(Addr p) {
            auto it = containing(p);
            if (it == regions.end() || (it->second.mode & (R | X)) != (R | X) || it->second.end - p < 4)
                return std::nullopt;
            uint32_t word;
            std::memcpy(&word, it->second.bytes.get() + (p - it->first), sizeof(word));
            return word;
        }
        static void checkParallelMode(unsigned mode) {
            // Windows cannot expose write-only or execute-only guest data
            // without temporarily changing the view's permissions.
            if (mode && !(mode & R)) throw std::runtime_error("dual JIT requires readable committed pages");
        }
        void validateParallel() const {
            if (arena.base())
                for (const auto& mapping : regions) checkParallelMode(mapping.second.mode);
        }
        void change(Addr start, Addr size, unsigned mode, int op) {
            const Addr end = start + size;
            if (!size || end <= start || start % page || size % page || mode > 7)
                throw std::runtime_error("invalid guest map");
            if (op == 0) {
                auto next = regions.lower_bound(start);
                if ((next != regions.end() && next->first < end) || containing(start) != regions.end())
                    throw std::runtime_error("overlapping guest map");
                auto it = regions.emplace(start, Region{end, mode, arena.allocate(start, size, mode)}).first;
                publish(start, it->second);
                return;
            }
            for (Addr p = start; p < end;) {
                auto i = containing(p);
                if (i == regions.end()) throw std::runtime_error("unmapped guest range");
                p = i->second.end;
            }
            // Unmap/protect can invalidate pointers and permissions. New mappings
            // never overlap live pages and need no invalidation.
            translations.fill({});
            split(start);
            split(end);
            auto it = regions.lower_bound(start);
            while (it != regions.end() && it->first < end) {
                arena.update(it->first, it->second, mode, op == 1);
                it->second.mode = op == 1 ? 0 : mode;
                publish(it->first, it->second);
                if (op == 1) it = regions.erase(it);
                else ++it;
            }
        }

        // Single-page libc operations can use checked pointers directly. Keep the
        // generic bounce buffer for split pages and the bounded string routines.
        bool transfer(guest::Operation op, const uint64_t* x, uint64_t& result) {
            using enum guest::Operation;
            const auto a = x[0], b = x[1], n = x[2];
            if (op == strings || op == prefix || op == length || op == checked_length) {
                // Let the host CRT compare/scan checked pages directly. Only
                // reach the generic split-page path if the answer is unknown.
                const bool compareText = op == strings || op == prefix;
                const auto bound       = op == prefix ? n : op == checked_length ? b : UINT64_MAX;
                if (!bound) {
                    result = 0;
                    return op == prefix;
                }
                auto count = std::min(bound, page - a % page);
                if (compareText) count = std::min(count, page - b % page);
                auto* left = reinterpret_cast<const char*>(translate(a, count, R));
                if (!left) return false;
                if (compareText) {
                    auto* right = reinterpret_cast<const char*>(translate(b, count, R));
                    if (!right) return false;
                    const int diff = std::strncmp(left, right, count);
                    if (diff || count == bound) {
                        result = guest::order(diff);
                        return true;
                    }
                }
                if (auto* end = static_cast<const char*>(std::memchr(left, 0, count))) {
                    result = compareText ? 0 : end - left;
                    return true;
                }
                if (count == bound) return false;
            }
            if (op == string_copy || op == padded_copy || op == last_char) {
                // Validate both ends before the first store. On a page split
                // the host must still be able to replay the original call.
                const bool padded = op == padded_copy;
                const Addr src    = op == last_char ? a : b;
                result            = a;
                if (padded && !n) return true;
                const size_t limit = page - src % page;
                const size_t scan  = padded ? std::min<size_t>(n, limit) : limit;
                const auto*  text  = translate(src, scan, R);
                if (!text) return false;
                const auto* end = static_cast<const uint8_t*>(std::memchr(text, 0, scan));
                if (!end && (!padded || n > scan)) return false;
                if (op == last_char) {
                    result = 0;
                    for (auto* it = end;; --it) {
                        if (*it == uint8_t(b)) {
                            result = a + (it - text);
                            break;
                        }
                        if (it == text) break;
                    }
                    return true;
                }
                const size_t length = end ? size_t(end - text) : scan;
                const size_t size   = padded ? n : length + 1;
                auto*        dest   = translate(a, size, W);
                if (!dest) return false;
                std::memmove(dest, text, length);
                if (size > length) std::memset(dest + length, 0, size - length);
                return true;
            }
            if (op == checked_copy || op == checked_fill) {
                if (n > x[3]) return false;
                op = op == checked_copy ? guest::Operation::copy : fill;
            }
            if (n && n <= page && op >= guest::Operation::copy && op <= find) {
                auto left = translate(a, n, op == guest::Operation::copy || op == fill ? W : R);
                if (left) {
                    result = a;
                    if (op == fill) {
                        std::memset(left, int(b & 255), n);
                        return true;
                    }
                    if (op == find) {
                        auto p = static_cast<uint8_t*>(std::memchr(left, int(b & 255), n));
                        result = p ? a + (p - left) : 0;
                        return true;
                    }
                    if (auto right = translate(b, n, R)) {
                        if (op == compare) result = guest::order(std::memcmp(left, right, n));
                        else std::memmove(left, right, n);
                        return true;
                    }
                }
            }
            return guest::transfer(*this, op, a, b, n, x[3], result);
        }

        size_t list(uint64_t* out, size_t count) const {
            if (out && count >= regions.size()) {
                for (const auto& [lo, r] : regions) {
                    *out++ = lo;
                    *out++ = r.end - 1;
                    *out++ = r.mode;
                }
            }
            return regions.size();
        }

        template <bool Store>
        bool copy(Addr addr, void* buffer, size_t n, unsigned access) {
            if (addr + n < addr) return false;
            if (n && n <= page) {
                if (auto p = translate(addr, n, access | (Store ? W : R))) {
                    if constexpr (Store) std::memcpy(p, buffer, n);
                    else std::memcpy(buffer, p, n);
                    return true;
                }
            }
            auto ptr = static_cast<uint8_t*>(buffer);
            while (n) {
                auto it = containing(addr);
                if (it == regions.end() || (it->second.mode & access) != access) return false;
                const auto bytes  = std::min(n, it->second.end - addr);
                auto       mapped = it->second.bytes.get() + (addr - it->first);
                arena.transfer<Store>(addr, mapped, ptr, bytes, it->second.mode);
                addr += bytes;
                ptr  += bytes;
                n    -= bytes;
            }
            return true;
        }
        bool read(Addr p, void* out, size_t n) { return copy<false>(p, out, n, R); }
        bool write(Addr p, const void* in, size_t n) { return copy<true>(p, const_cast<void*>(in), n, W); }
        bool executable(Addr p, size_t n) {
            auto i = regions.upper_bound(p);
            if (i != regions.begin()) --i;
            for (; i != regions.end() && i->first < p + n; ++i)
                if (i->second.end > p && (i->second.mode & X)) return true;
            return false;
        }
    };

    struct Cpu final : A64::UserCallbacks {
        std::shared_ptr<AddressSpace> space;
        Memory                        mem;
        bool                          secondary{}, running{}, countImports{true};
        const unsigned                compilerCount, processorId;
        LaneTls                       laneTls{};
        const State*                  boundState{};
        const ThreadQueries*          boundQueries{};
        uint64_t                      remaining{}, elapsed{};
        guest::Bridge&                bridge;
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point>      counterStart;
        uint64_t                              counterBase{};
        static constexpr unsigned             frequency = 600000000;
        FastCall                              fastCall{};
        void*                                 fastContext{};
        Addr                                  stop{};
        int                                   event{};
        bool                                  started{};
        char                                  error[192]{};
        std::shared_ptr<A64::SharedCodeCache> cache;
        std::unique_ptr<A64::Jit>             jit;

        std::array<std::unique_ptr<Cpu>, maxLanes - 1> peers;
        bool parallel() const { return secondary || peers.front() != nullptr; }
        template <class F>
        void eachPeer(F visit) {
            for (auto& peer : peers) {
                if (!peer) break;
                visit(*peer);
            }
        }
        void invalidateCode(Addr address, size_t size) {
            jit->InvalidateCacheRange(address, size);
            eachPeer([&](Cpu& peer) { peer.jit->InvalidateCacheRange(address, size); });
        }

        Cpu(guest::Bridge& imports,
            Addr           stopPc,
            const wchar_t* cacheDir,
            unsigned       workers,
            Cpu*           parent = nullptr,
            unsigned       lane   = 0)
        : space(parent ? parent->space : std::make_shared<AddressSpace>()),
          mem(*space),
          secondary(parent != nullptr),
          compilerCount(workers),
          processorId(lane),
          bridge(imports),
          stop(stopPc) {
            if (parent) {
                countImports = parent->countImports;
                cache        = parent->cache;
                counterStart = parent->counterStart;
                counterBase  = parent->counterBase;
            } else {
                A64::SharedCodeCacheConfig storage;
                storage.worker_count = workers;
                if (cacheDir) {
                    storage.persistent_directory = cacheDir;
#ifdef NL_COUNTED_TRACES
                    storage.persistent_directory /= L"trace-v10";
#endif
                    // Hold the restored hot working set plus the newly warmed world
                    // without repeatedly retiring regions during level loading.
                    storage.capacity_bytes = 512ull << 20;
                }
                cache = std::make_shared<A64::SharedCodeCache>(storage);
            }
            A64::UserConfig cfg{};
            cfg.processor_id = lane;
            if (auto base = mem.fastBase()) {
                cfg.fastmem_pointer = base;
#if A2E_DYNARMIC_SHARDED_MONITOR
                // The pinned x64 emitter uses the same shared bucket epochs and
                // per-lane reservation as the callback path. High addresses
                // and protection faults must keep their checked callbacks.
                cfg.fastmem_exclusive_access               = true;
                cfg.recompile_on_exclusive_fastmem_failure = false;
#endif
                cfg.fastmem_address_space_bits   = addressBits;
                cfg.silently_mirror_fastmem      = false;
                cfg.recompile_on_fastmem_failure = false;
            }
            // The primary does all cold translation. The optional third
            // lane needs a smaller private cache for short overlapping jobs.
            constexpr std::array<unsigned, maxLanes> singleCompiler{192, 192, 96}, multiCompiler{256, 128, 96};
            cfg.code_cache_size               = (workers == 1 ? singleCompiler : multiCompiler).at(lane) << 20;
            cfg.callbacks                     = this;
            cfg.cntfrq_el0                    = frequency;
            cfg.global_monitor                = &space->monitor;
            cfg.shared_code_cache             = cache;
            cfg.tpidr_el0                     = &laneTls.tpidr;
            cfg.page_table                    = mem.fastBase() ? nullptr : mem.pages.data();
            cfg.page_table_address_space_bits = addressBits;
            cfg.silently_mirror_page_table    = false;
            cfg.detect_misaligned_access_via_page_table                  = 16 | 32 | 64 | 128;
            cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
            // The table holds page deltas. Memory callbacks never modify the
            // guest register set, even on faults; retain precise halt checks.
            cfg.absolute_offset_page_table      = true;
            cfg.memory_callbacks_preserve_state = true;
            cfg.check_halt_on_memory_access     = true;
            jit                                 = std::make_unique<A64::Jit>(cfg);
        }

        void fail(const char* what, Addr addr, size_t detail) {
            if (event != -1) std::snprintf(error, sizeof(error), "%s at %#llx (%zu)", what, addr, detail);
            event = -1;
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        }
        std::optional<uint32_t> MemoryReadCode(Addr p) override {
            uint32_t insn;
            if (!mem.copy<false>(p, &insn, sizeof(insn), X)) return std::nullopt;
            return insn;
        }
        template <class T>
        T load(Addr p) {
            T v{};
            if (!mem.read(p, &v, sizeof(v))) fail("read", p, sizeof(v));
            return v;
        }
        template <class T>
        void store(Addr p, T v) {
            if (!mem.write(p, &v, sizeof(v))) fail("write", p, sizeof(v));
        }
        // The shared monitor arbitrates exclusive reservations; a normal
        // store by the other lane can still race the final comparison.
        template <class T>
        bool exclusive(Addr p, T value, T expected) {
            if (!parallel()) {
                if (load<T>(p) != expected || event < 0) return false;
                store(p, value);
                return event >= 0;
            }
            auto* dest = mem.atomicTarget(p, sizeof(T));
            if (!dest) {
                fail("exclusive write", p, sizeof(T));
                return false;
            }
            if constexpr (sizeof(T) == 16) {
                alignas(
                    16
                ) long long cmp[2]{std::bit_cast<long long>(expected[0]), std::bit_cast<long long>(expected[1])};
                return _InterlockedCompareExchange128(
                           reinterpret_cast<long long*>(dest),
                           std::bit_cast<long long>(value[1]),
                           std::bit_cast<long long>(value[0]),
                           cmp
                       )
                    != 0;
            } else {
                return std::atomic_ref<T>(*reinterpret_cast<T*>(dest)).compare_exchange_strong(expected, value);
            }
        }
#define MEMORY_CALLBACKS(bits, T)                                                                                      \
    T    MemoryRead##bits(Addr p) override { return load<T>(p); }                                                      \
    void MemoryWrite##bits(Addr p, T v) override { store(p, v); }                                                      \
    bool MemoryWriteExclusive##bits(Addr p, T v, T old) override { return exclusive(p, v, old); }
        MEMORY_CALLBACKS(8, uint8_t)
        MEMORY_CALLBACKS(16, uint16_t)
        MEMORY_CALLBACKS(32, uint32_t)
        MEMORY_CALLBACKS(64, uint64_t)
        MEMORY_CALLBACKS(128, A64::Vector)
#undef MEMORY_CALLBACKS

        void InterpreterFallback(Addr pc, size_t n) override { fail("unsupported instruction", pc, n); }
        void ExceptionRaised(Addr pc, A64::Exception ex) override { fail("guest exception", pc, size_t(ex)); }
        void AddTicks(uint64_t n) override {
            remaining -= std::min(n, remaining);
            elapsed   += n;
        }
        uint64_t GetTicksRemaining() override { return remaining; }
        uint64_t GetCNTPCT() override {
            if (!counterStart) return elapsed;
            using CounterTicks = std::chrono::duration<uint64_t, std::ratio<1, frequency>>;
            return counterBase + std::chrono::duration_cast<CounterTicks>(Clock::now() - *counterStart).count();
        }

        // Audited Android libc++ ABI: the signed strong count minus one is
        // stored after the vptr. A failed promotion must never revive -1.
        bool tryLockWeak(Addr object, Addr& result) noexcept {
            if (!object || object > UINT64_MAX - 15) return false;
            const Addr address = object + 8;
            auto*      dest    = mem.atomicTarget(address, sizeof(uint64_t));
            if (!dest) return false;
            std::atomic_ref<uint64_t> owners(*reinterpret_cast<uint64_t*>(dest));
            auto& monitor = space->monitor;
            // Share the JIT's reservation protocol, including same-value
            // writes. Bound contention to one attempt, then tail-call the
            // original guest loop with the incoming argument and LR intact.
            monitor.ReadAndMark<uint64_t>(processorId, address, [&] { return owners.load(std::memory_order_acquire); });
            return monitor.DoExclusiveOperation<uint64_t>(processorId, address, [&](uint64_t expected) {
                if (expected == UINT64_MAX) {
                    result = 0;
                    return true;
                }
                if (expected >= INT64_MAX || !owners.compare_exchange_strong(expected, expected + 1)) return false;
                result = object;
                return true;
            });
        }

        void CallSVC(uint32_t imm) override {
            if (event < 0) return;
            using guest::Operation;
            const auto pc = jit->GetPC() - 4;
            if (pc == stop && imm == 1) {
                event = 2;
                jit->HaltExecution();
                return;
            }
            auto offset = pc - bridge.base;
            if (imm || offset % 8 || offset / 8 >= bridge.count) {
                fail("unexpected SVC", pc, imm);
                return;
            }
            auto&      slot = bridge.slots[offset / 8];
            const auto op   = slot.op;
            const auto x    = jit->GetRegisterData();
            uint64_t   result{};
            if (slot.reserved && fastCall) {
                auto action = fastCall(fastContext, slot.reserved, x.data(), &result);
                if (action == FastResult::failed) {
                    fail("native import", pc, slot.reserved);
                    return;
                }
                if (action == FastResult::defer) {
                    event = 1;
                    jit->HaltExecution();
                    return;
                }
                if (action == FastResult::reschedule) {
                    event = rescheduleEvent;
                    jit->HaltExecution();
                }
            } else if (op == Operation::ndk_weak_lock) {
                if (!tryLockWeak(x[0], result)) {
                    event = 1;
                    jit->HaltExecution();
                    return;
                }
            } else if (op >= Operation::allocate && op <= Operation::unlock && bridge.unary) {
                result = bridge.unary(static_cast<uint32_t>(op), x[0]);
            } else if (op == Operation::parse_double) {
                // strtod needs a stable, terminated input even during a parallel slice.
                char       input[128];
                const auto count = std::min<size_t>(sizeof input, page - x[0] % page);
                if (!mem.read(x[0], input, count) || !std::memchr(input, 0, count)) {
                    event = 1;
                    jit->HaltExecution();
                    return;
                }
                jit->SetVector(0, {std::bit_cast<uint64_t>(std::strtod(input, nullptr)), 0});
            } else if (op == Operation::remainder_double) {
                const auto a = std::bit_cast<double>(jit->GetVector(0)[0]);
                const auto b = std::bit_cast<double>(jit->GetVector(1)[0]);
                jit->SetVector(0, {std::bit_cast<uint64_t>(std::fmod(a, b)), 0});
            } else if (op == Operation::sincos_float) {
                const auto value = std::bit_cast<float>(uint32_t(jit->GetVector(0)[0]));
                store(x[0], std::sin(value));
                if (event < 0) return;
                store(x[1], std::cos(value));
                if (event < 0) return;
            } else if (
                op == Operation::remainder_float || (op >= Operation::atan2_float && op <= Operation::exp2_float)
            ) {
                const auto a = std::bit_cast<float>(uint32_t(jit->GetVector(0)[0]));
                const auto b = std::bit_cast<float>(uint32_t(jit->GetVector(1)[0]));
                float      value;
                switch (op) {
                case Operation::atan2_float:
                    value = std::atan2(a, b);
                    break;
                case Operation::sin_float:
                    value = std::sin(a);
                    break;
                case Operation::cos_float:
                    value = std::cos(a);
                    break;
                case Operation::asin_float:
                    value = std::asin(a);
                    break;
                case Operation::acos_float:
                    value = std::acos(a);
                    break;
                case Operation::tan_float:
                    value = std::tan(a);
                    break;
                case Operation::atan_float:
                    value = std::atan(a);
                    break;
                case Operation::exp_float:
                    value = std::exp(a);
                    break;
                case Operation::exp2_float:
                    value = std::exp2(a);
                    break;
                case Operation::pow_float:
                    value = std::pow(a, b);
                    break;
                default:
                    value = std::fmod(a, b);
                    break;
                }
                jit->SetVector(0, {std::bit_cast<uint32_t>(value), 0});
            } else if (op == Operation::scale_float) {
                auto value = std::bit_cast<float>(uint32_t(jit->GetVector(0)[0]));
                value      = std::ldexp(value, int32_t(x[0]));
                jit->SetVector(0, {std::bit_cast<uint32_t>(value), 0});
            } else if (op == Operation::fallback || !mem.transfer(op, x.data(), result)) {
                // Never mutate PC or invalidate translated code inside a JIT
                // callback. The host dispatches the call once Run has returned.
                event = 1;
                jit->HaltExecution();
                return;
            }
            if (countImports) {
                if (parallel()) std::atomic_ref<uint64_t>(slot.calls).fetch_add(1, std::memory_order_relaxed);
                else ++slot.calls;
            }
            jit->SetRegister(0, result);
        }

        int run(State& s, uint64_t& budget, bool switched) {
            started   = true;
            remaining = budget;
            event     = 0;
            if (switched) jit->ClearExclusiveState();
            laneTls.tpidr = s.tls;
            // Counted runs must still pass through the ordinary callback.
            laneTls.active = !countImports && fastCall && boundState == &s ? boundQueries : nullptr;
            // The stub address alone is not authorization: other clients
            // can use this slot for unrelated calls in the same code cache.
            constexpr size_t weakSlot = (weakLockPc - queryBase) / 8;
            laneTls.weakLock = !countImports && bridge.base == queryBase && bridge.count > weakSlot
                            && bridge.slots[weakSlot].op == guest::Operation::ndk_weak_lock
                            && !bridge.slots[weakSlot].reserved;
            jit->SetRegisters(s.x);
            jit->SetSP(s.sp);
            jit->SetPC(s.pc);
            jit->SetVectors(s.v);
            jit->SetPstate(s.pstate);
            jit->SetFpcr(s.fpcr);
            jit->SetFpsr(s.fpsr);
            struct Execution {
                bool& active;
                ~Execution() { active = false; }
            } guard{running};
            running           = true;
            const auto reason = jit->Run();
            s.x               = jit->GetRegisters();
            s.sp              = jit->GetSP();
            s.pc              = event == 2 ? stop : jit->GetPC();
            s.tls             = laneTls.tpidr;
            s.v               = jit->GetVectors();
            s.pstate          = jit->GetPstate();
            s.fpcr            = jit->GetFpcr();
            s.fpsr            = jit->GetFpsr();
            budget            = remaining;
            if (Dynarmic::Has(reason, Dynarmic::HaltReason::CacheInvalidation) && !event) return 3;
            return event;
        }
    };

    template <class F>
    int checked(Cpu* cpu, F fn) noexcept {
        try {
            return fn();
        } catch (const std::exception& e) {
            std::snprintf(cpu->error, sizeof(cpu->error), "%s", e.what());
        } catch (...) {
            std::snprintf(cpu->error, sizeof(cpu->error), "Dynarmic failure");
        }
        return -1;
    }


    Cpu* nl_dyn_create(guest::Bridge* bridge, Addr stop, const wchar_t* cacheDir) noexcept {
        return nl_dyn_create_with_workers(bridge, stop, cacheDir, 1);
    }
    Cpu*
    nl_dyn_create_with_workers(guest::Bridge* bridge, Addr stop, const wchar_t* cacheDir, unsigned workers) noexcept {
        if (!bridge || !workers || workers > 4) return nullptr;
        try {
            return new Cpu(*bridge, stop, cacheDir, workers);
        } catch (...) {
            return nullptr;
        }
    }
    Cpu* nl_dyn_peer(Cpu* cpu) { return nl_dyn_peer_at(cpu, 1); }
    Cpu* nl_dyn_peer_at(Cpu* cpu, unsigned lane) {
        if (!cpu || cpu->secondary || cpu->running || !lane || lane >= maxLanes) return nullptr;
        if (lane > 1 && !cpu->peers[lane - 2]) return nullptr;
        auto& peer = cpu->peers[lane - 1];
        if (!peer)
            checked(cpu, [&] {
                cpu->mem.validateParallel();
                peer = std::make_unique<Cpu>(cpu->bridge, cpu->stop, nullptr, cpu->compilerCount, cpu, lane);
                return 0;
            });
        return peer.get();
    }
    void nl_dyn_realtime(Cpu* cpu) {
        if (cpu->counterStart) return;
        cpu->counterBase  = cpu->elapsed;
        cpu->counterStart = Cpu::Clock::now();
        cpu->eachPeer([&](Cpu& peer) {
            peer.counterStart = cpu->counterStart;
            peer.counterBase  = cpu->counterBase;
        });
    }
    void nl_dyn_count_imports(Cpu* cpu, bool enabled) {
        cpu->countImports = enabled;
        cpu->eachPeer([&](Cpu& peer) { peer.countImports = enabled; });
    }
    void nl_dyn_bind_queries(Cpu* cpu, const State* state, const ThreadQueries* queries) {
        cpu->boundState   = state;
        cpu->boundQueries = cpu->bridge.base == queryBase && cpu->bridge.count >= queryNames.size() ? queries : nullptr;
    }
    void nl_dyn_set_fast_call(Cpu* cpu, void* context, FastCall call) {
        cpu->fastContext = context;
        cpu->fastCall    = call;
    }
    void        nl_dyn_destroy(Cpu* cpu) { delete cpu; }
    const char* nl_dyn_error(Cpu* cpu) { return cpu->error; }
    void        nl_dyn_stop(Cpu* cpu) { cpu->jit->HaltExecution(); }
    void        nl_dyn_slice_yield(Cpu* cpu, bool request) {
        constexpr auto reason = Dynarmic::HaltReason::UserDefined2;
        if (request) cpu->jit->HaltExecution(reason);
        else cpu->jit->ClearHalt(reason);
    }
    int nl_dyn_run(Cpu* cpu, State* state, uint64_t* budget, bool switched) {
        return checked(cpu, [&] { return cpu->run(*state, *budget, switched); });
    }
    int nl_dyn_map(Cpu* cpu, Addr start, size_t size, unsigned mode, int op) {
        return checked(cpu, [&] {
            if (cpu->secondary || cpu->running) throw std::runtime_error("map outside scheduler");
            if (cpu->parallel() && op != 1 && cpu->mem.fastBase()) Memory::checkParallelMode(mode);
            if ((cpu->started || cpu->parallel()) && cpu->mem.executable(start, size)) {
                cpu->invalidateCode(start, size);
            }
            if (op) cpu->eachPeer([](Cpu& peer) { peer.mem.invalidate(); });
            cpu->mem.change(start, size, mode, op);
            return 0;
        });
    }
    size_t nl_dyn_regions(Cpu* cpu, uint64_t* out, size_t count) { return cpu->mem.list(out, count); }
    int    nl_dyn_copy(Cpu* cpu, Addr p, void* data, size_t n, bool write) {
        return checked(cpu, [&] {
            // Debugger/loader writes may initialize read-only ELF segments.
            // Imports must respect guest permissions even in single-lane mode.
            if (cpu->running) {
                bool ok = write ? cpu->mem.write(p, data, n) : cpu->mem.read(p, data, n);
                if (!ok) throw std::runtime_error("invalid guest callback transfer");
                return 0;
            }
            if (write && (cpu->started || cpu->parallel()) && cpu->mem.executable(p, n)) {
                if (cpu->secondary) throw std::runtime_error("code write outside scheduler");
                cpu->invalidateCode(p, n);
            }
            bool ok = write ? cpu->mem.copy<true>(p, data, n, 0) : cpu->mem.copy<false>(p, data, n, 0);
            if (!ok) throw std::runtime_error("unmapped host transfer");
            return 0;
        });
    }
    int nl_dyn_register(Cpu* cpu, const char* identity, Addr addr, size_t size) {
        return checked(cpu, [&] {
            cpu->cache->RegisterImage(identity, addr, size, [cpu](Addr p) { return cpu->mem.imageWord(p); }, false);
            return 0;
        });
    }
    int nl_dyn_prime(Cpu* cpu, const TraceRequest* requests, size_t count, PrimeStats* stats) {
        return checked(cpu, [&]() -> int {
#ifdef NL_COUNTED_TRACES
            if (!stats || !requests || !count || count > 4096 || cpu->secondary || cpu->started || cpu->parallel())
                throw std::runtime_error("invalid trace warm-up");
            using Access        = A64::SharedCodeCacheAccess;
            auto& cache         = *cpu->cache;
            *stats              = {};
            const auto before   = cache.GetStatistics();
            const auto guided   = Access::GuidedCount(cache);
            const auto deadline = Cpu::Clock::now() + std::chrono::seconds(2);
            // Keep a small amount of work queued. Never block startup on
            // rejected regions or force execution of an uncompiled block.
            auto room = [&](uint64_t cap) {
                while (Cpu::Clock::now() < deadline) {
                    if (cache.GetStatistics().pending_jobs <= cap) return true;
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
                return false;
            };
            for (size_t i = 0; i < count; ++i) {
                const auto& seed = requests[i];
                if ((seed.pc & 3) || seed.pc >= (1ull << addressBits) || (seed.fpcr & ~0x07c80000u)
                    || seed.preferred > 64 || !cpu->mem.imageWord(seed.pc))
                    throw std::runtime_error("invalid precompile seed");
                if (!room(Access::precompile_limit - 1)) break;
                A64::SharedCodeSnapshot job;
                job.location = seed.pc | (uint64_t(seed.fpcr) << 37);
                if (Access::RestoreForLocation(cache, job.location)) continue;
                job.revision = Access::Revision(cache);
                Access::Capture(job, *cpu);
                if (seed.preferred) job.preferred_pc = seed.pc + (seed.preferred - 1) * 4;
                if (Access::Request(cache, std::move(job), true)) ++stats->submitted;
            }
            room(0);
            const auto after = cache.GetStatistics();
            stats->compiled  = after.compiled_blocks - before.compiled_blocks;
            stats->restored  = after.restored_blocks - before.restored_blocks;
            stats->guided    = Access::GuidedCount(cache) - guided;
            stats->pending   = after.pending_jobs;
            return 0;
#else
            throw std::runtime_error("precompilation requires NL_COUNTED_TRACES");
#endif
        });
    }
    uint64_t nl_dyn_lane_ticks(const Cpu* cpu) { return cpu->elapsed; }
    void     nl_dyn_counters(Cpu* cpu, uint64_t* out) {
        auto s = cpu->jit->GetCacheStatistics();
        out[0] = cpu->elapsed;
        out[1] = s.compiled_blocks;
        out[2] = s.hot_samples;
        out[3] = s.shared_cache_hits;
        cpu->eachPeer([&](Cpu& peer) {
            uint64_t other[4];
            nl_dyn_counters(&peer, other);
            for (size_t i = 0; i < 4; ++i) out[i] += other[i];
        });
    }
    int nl_dyn_stats(Cpu* cpu, uint64_t* out) {
        return checked(cpu, [&] {
            cpu->cache->FlushPersistence();
            auto s = cpu->cache->GetStatistics();
            out[0] = cpu->jit->GetCacheStatistics().compiled_blocks;
            out[1] = s.compiled_blocks;
            out[2] = s.restored_blocks;
            out[3] = s.persisted_regions;
            out[4] = s.persistence_failures;
            out[5] = cpu->elapsed;
            cpu->eachPeer([&](Cpu& peer) {
                out[0] += peer.jit->GetCacheStatistics().compiled_blocks;
                out[5] += peer.elapsed;
            });
            return 0;
        });
    }
} // namespace nldyn

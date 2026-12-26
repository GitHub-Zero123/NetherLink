#include "runtime.hpp"
#include "graphics.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <bit>
#include <cmath>
#include <cstring>
#include <thread>
#include <format>
#include <iostream>

namespace apk {
    namespace {
        using guest::Operation;
        const std::unordered_map<string, Operation> fast{
            {"memcpy", Operation::copy},
            {"memmove", Operation::copy},
            {"memset", Operation::fill},
            {"memcmp", Operation::compare},
            {"memchr", Operation::find},
            {"strlen", Operation::length},
            {"strcmp", Operation::strings},
            {"strncmp", Operation::prefix},
            {"strcpy", Operation::string_copy},
            {"strncpy", Operation::padded_copy},
            {"strrchr", Operation::last_char},
            {"atof", Operation::parse_double},
            {"fmod", Operation::remainder_double},
            {"expf", Operation::exp_float},
            {"exp2f", Operation::exp2_float},
            {"__strlen_chk", Operation::checked_length},
            {"__memcpy_chk", Operation::checked_copy},
            {"__memmove_chk", Operation::checked_copy},
            {"__memset_chk", Operation::checked_fill},
            {"fmodf", Operation::remainder_float},
            {"sincosf", Operation::sincos_float},
            {"atan2f", Operation::atan2_float},
            {"sinf", Operation::sin_float},
            {"cosf", Operation::cos_float},
            {"asinf", Operation::asin_float},
            {"acosf", Operation::acos_float},
            {"tanf", Operation::tan_float},
            {"atanf", Operation::atan_float},
            {"powf", Operation::pow_float},
            {"ldexpf", Operation::scale_float}
        };
        enum class Native : uint32_t {
            self = 1,
            specific,
            lock,
            unlock,
            tryLock,
            ndkTryLock,
            duplicateString,
            alignedAllocation,
            semWait,
            semPost,
            getEnv,
            jniIdentity,
            jniZero,
            steadyClock,
            systemClock,
            allocate,
            release,
            profiler,
            disconnected,
            errLocation,
            clock,
            timeOfDay,
            broadcast,
            signal,
            caret,
            timeSeconds,
            findChar,
            readLock,
            readUnlock,
        };
        const std::unordered_map<string, Native> nativeImports{
            {"gettid", Native::self},
            {"pthread_self", Native::self},
            {"pthread_getspecific", Native::specific},
            {"pthread_mutex_lock", Native::lock},
            {"pthread_mutex_unlock", Native::unlock},
            {"pthread_mutex_trylock", Native::tryLock},
            {"strdup", Native::duplicateString},
            {"posix_memalign", Native::alignedAllocation},
            {"sem_post", Native::semPost},
            {"vm:6", Native::getEnv},
            {"jni:15", Native::jniZero},
            {"jni:19", Native::jniZero},
            {"jni:20", Native::jniIdentity},
            {"jni:50", Native::caret},
            {"time", Native::timeSeconds},
            {"strchr", Native::findChar},
            {"sem_wait", Native::semWait},
            {"sem_trywait", Native::semWait},
            {"ndk:try_lock", Native::ndkTryLock},
            {"ndk:read_lock", Native::readLock},
            {"ndk:read_unlock", Native::readUnlock},
            {"ndk:steady_clock", Native::steadyClock},
            {"ndk:system_clock", Native::systemClock},
            {"malloc", Native::allocate},
            {"free", Native::release},
            {"__errno", Native::errLocation},
            {"_ZN5tracy11GetProfilerEv", Native::profiler},
            {"___tracy_connected", Native::disconnected},
            {"clock_gettime", Native::clock},
            {"gettimeofday", Native::timeOfDay},
            {"pthread_cond_broadcast", Native::broadcast},
            {"pthread_cond_signal", Native::signal}
        };
        using GLScalar = Graphics::Scalar;
        const std::unordered_map<string, GLScalar> graphicsImports{
            {"glBindTexture", GLScalar::texture},
            {"glBindBuffer", GLScalar::buffer},
            {"glTexParameteri", GLScalar::parameter},
            {"glUniform1i", GLScalar::uniform},
            {"glActiveTexture", GLScalar::active},
            {"glUseProgram", GLScalar::program},
            {"glEnable", GLScalar::enable},
            {"glDisable", GLScalar::disable}
        };
        uint64_t capacity(size_t size) {
            auto step = size <= 4096 ? 16ull : 1ull << (std::bit_width(size) - 5);
            return (std::max<size_t>(size, 1) + step - 1) & ~(step - 1);
        }
    } // namespace
    Host::Host(Source& apk, const wchar_t* cache, unsigned lanes, unsigned workers, bool weakLock)
    : nativeWeakLock(weakLock),
      laneLimit(lanes),
      slots((stop - traps) / 8),
      bridge{traps, slots.size(), slots.data(), nullptr, nullptr},
      cpu(nldyn::nl_dyn_create_with_workers(&bridge, stop, cache, workers), nldyn::nl_dyn_destroy),
      source(apk),
      caching(cache != nullptr) {
        if (!cpu) throw std::runtime_error("cannot create ARM64 CPU");
        if (!lanes || lanes > nldyn::maxLanes) throw std::runtime_error("invalid guest lane count");
        // The native host never reads per-import counts. Keeping the slot
        // table read-only avoids bouncing its cache lines between JIT lanes.
        nl_dyn_count_imports(cpu.get(), false);
        nl_dyn_set_fast_call(cpu.get(), this, fastImport);
        using namespace std::chrono;
        start    = gameTime.read();
        epoch    = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() - start;
        storage  = memoryStorage(source);
        profiler = alloc(page);
        map(traps, stop - traps + page, 5);
        put<uint32_t>(stop, 0xd4000021);
        static_assert(traps == nldyn::queryBase);
        for (size_t i = 0; i < nldyn::queryNames.size(); ++i)
            if (trap(nldyn::queryNames[i]) != traps + 8 * i)
                throw std::runtime_error("invalid thread query stub layout");
        if (nativeWeakLock && trap("ndk:weak_lock") != nldyn::weakLockPc)
            throw std::runtime_error("invalid weak promotion stub layout");
        threads.emplace_back();
        map(0x1000000, 8 << 20, 3);
        state().tls            = alloc(page);
        thread().queries.id    = 1;
        thread().queries.error = alloc(4);
        vm                     = table("vm:", 8);
        env                    = table("jni:", 233);
        activity               = object(string(activityClass));
        assets                 = object("android/content/res/AssetManager");
        config                 = object("android/content/res/Configuration");
        classLoader            = object("java/lang/ClassLoader");
        window                 = alloc(8);
        auto standard          = alloc(page);
        dataSymbols["__sF"]    = standard;
        for (auto [key, p] : std::initializer_list<std::pair<string, Addr>>{
                 {"stdin", standard},
                 {"stdout", standard + 152},
                 {"stderr", standard + 304},
                 {"environ", alloc(8)}
             }) {
            auto ref = alloc(8);
            put(ref, p);
            dataSymbols[key] = ref;
        }
    }
    void Host::check(int result) const {
        if (result < 0) throw std::runtime_error(nl_dyn_error(activeCpu()));
    }
    void Host::map(Addr addr, size_t size, unsigned mode) { check(nl_dyn_map(cpu.get(), addr, size, mode, 0)); }
    void Host::read(Addr addr, void* out, size_t n) const {
        if (n) check(nl_dyn_copy(activeCpu(), addr, out, n, false));
    }
    void Host::write(Addr addr, const void* in, size_t n) {
        if (n) check(nl_dyn_copy(activeCpu(), addr, const_cast<void*>(in), n, true));
    }
    string Host::text(Addr addr, size_t max) const {
        string result;
        char   buf[256];
        while (result.size() < max && result.size() < (1 << 20)) {
            auto n = std::min<size_t>({sizeof(buf), page - addr % page, max - result.size()});
            read(addr, buf, n);
            auto at = std::find(buf, buf + n, 0);
            result.append(buf, at);
            if (at != buf + n) return result;
            addr += n;
        }
        if (result.size() == max) return result;
        throw std::runtime_error("unterminated guest string");
    }
    Addr Host::alloc(size_t n, size_t align) {
        constexpr auto ceiling = heapBase + (2560ull << 20);
        if (!std::has_single_bit(align) || align > (1 << 30)) throw std::runtime_error("bad alignment");
        auto ptr = (top + align - 1) & ~(align - 1);
        if (ptr >= ceiling || n > ceiling - ptr) throw std::runtime_error("guest heap exhausted");
        top = ptr + std::max<size_t>(n, 1);
        if (top > end) {
            constexpr Addr chunk = 16 << 20;
            auto           next  = (top + chunk - 1) & ~(chunk - 1);
            map(end, next - end, 3);
            end = next;
        }
        return ptr;
    }
    Addr Host::allocate(size_t n, size_t align, bool clear) {
        if (n > 2560ull << 20) throw std::runtime_error("oversized allocation");
        auto  cap  = capacity(n);
        auto& pool = freeLists[cap];
        if (!pool.empty() && align <= 16) {
            auto&      record = pool.back();
            const auto ptr    = record.key();
            if (clear) write(ptr, Bytes(n).data(), n);
            record.mapped() = n;
            if (!sizes.insert(std::move(record)).inserted) throw std::runtime_error("duplicate allocation");
            pool.pop_back();
            return ptr;
        }
        auto ptr = alloc(cap, std::max<size_t>(align, 16));
        starts.push_back(ptr);
        sizes.emplace(ptr, n);
        return ptr;
    }
    void Host::release(Addr p) {
        if (!p) return;
        auto found = sizes.find(p);
        if (found == sizes.end()) throw std::runtime_error("invalid guest free");
        auto& pool = freeLists.at(capacity(found->second));
        pool.push_back(sizes.extract(found));
    }
    Addr Host::cstring(const string& s) {
        auto ref = alloc(s.size() + 1);
        write(ref, s.c_str(), s.size() + 1);
        return ref;
    }
    // In a JIT callback, state() is a stale snapshot. Only use the live
    // argument registers, and defer anything that may modify executable maps.
    nldyn::FastResult Host::fastImport(void* context, uint32_t code, const uint64_t* args, uint64_t* out) noexcept {
        auto& host = *static_cast<Host*>(context);
        return host.invokeFast(host.current, code, args, out);
    }
    nldyn::FastResult Host::workerImport(void* context, uint32_t code, const uint64_t* args, uint64_t* out) noexcept {
        // No EGL context is current on this thread. Dispatch such calls at
        // the rendezvous, never from a secondary CPU callback.
        if (code >= uint32_t(GLScalar::texture)) return nldyn::FastResult::defer;
        auto& lane = *static_cast<Lane*>(context);
        return lane.host.invokeFast(lane.tid, code, args, out);
    }
    void Host::enableWorkers() {
        auto attach = [&](unsigned index) {
            auto* lane = nldyn::nl_dyn_peer_at(cpu.get(), index);
            if (!lane) throw std::runtime_error(std::string("cannot attach worker: ") + nl_dyn_error(cpu.get()));
            return lane;
        };
        auto* second = attach(1);
        // Give the occasional third lane the unpartitioned pool before
        // splitting the persistent foreground/background pair.
        if (laneLimit == 3) {
            extra.emplace(*this, attach(2), PerformancePool{});
            nldyn::nl_dyn_set_fast_call(extra->executor.cpu, &*extra, workerImport);
        }
        worker.emplace(*this, second, performancePool);
        nldyn::nl_dyn_set_fast_call(second, &*worker, workerImport);
    }
    nldyn::FastResult Host::invokeFast(size_t tid, uint32_t code, const uint64_t* args, uint64_t* out) noexcept {
        // Mutex operations synchronize per address slot. Thread identity,
        // TLS keys, errno slots and clock anchors are immutable during Run.
        switch (Native(code)) {
        case Native::lock:
        case Native::tryLock:
        case Native::ndkTryLock:
        case Native::unlock: {
            using Result  = GuestMutexes::Result;
            const auto op = Native(code);
            // tid is published before either guest runs and cleared only
            // after all workers finish. Never use a transient busy() here.
            const auto rc = locks.fast(args[0], unsigned(tid), op == Native::unlock, worker && worker->tid);
            if (rc == Result::defer || (rc == Result::busy && op == Native::lock)) return nldyn::FastResult::defer;
            if (op == Native::ndkTryLock) *out = rc == Result::success;
            else *out = rc == Result::busy ? 16 : 0;
            break;
        }
        case Native::readLock:
        case Native::readUnlock: {
            const bool release = Native(code) == Native::readUnlock;
            const Addr address = args[0];
            if (!readers.lock || !locks.whileIdle(address, worker && worker->tid, [&]() noexcept {
                    return NdkReaders::adjust(activeCpu(), address, release);
                }))
                return nldyn::FastResult::defer;
            *out = 0;
            break;
        }
        case Native::caret: {
            // Only the read-only GameActivity query can bypass general JNI.
            auto i = ids.find(args[2]);
            if (args[0] != env || args[1] != activity || i == ids.end() || i->second.type != activityClass
                || i->second.name != "getCaretPosition" || i->second.signature != "()I")
                return nldyn::FastResult::defer;
            *out = editor.caret();
            break;
        }
        case Native::timeSeconds:
            if (args[0]) return nldyn::FastResult::defer;
            *out = (gameTime.read() + epoch) / 1000000000;
            break;
        case Native::self:
            *out = tid + 1;
            break;
        case Native::specific:
            *out = threads[tid].specific(args[0]);
            break;
        case Native::errLocation:
            *out = threads[tid].queries.error;
            break;
        case Native::steadyClock:
            *out = gameTime.read();
            break;
        case Native::systemClock:
            *out = (gameTime.read() + epoch) / 1000;
            break;
        default:
            return invokeShared(code, args, out);
        }
        return nldyn::FastResult::handled;
    }
    std::unique_lock<std::mutex> Host::lockWhilePaired(std::mutex& mutex) {
        // Only the foreground submits work. After observing idle (acquire),
        // no new callback can start until it submits the next slice.
        if (!worker || !worker->tid) return {};
        if (!worker->executor.busy() && (!extra || !extra->executor.busy())) return {};
        std::unique_lock lock(mutex, std::defer_lock);
        for (int i = 0; i < 16; ++i) {
            if (lock.try_lock()) return lock;
            YieldProcessor();
        }
        lock.lock();
        return lock;
    }

    nldyn::FastResult Host::invokeShared(uint32_t code, const uint64_t* args, uint64_t* out) noexcept {
        using Result    = nldyn::FastResult;
        auto&      host = *this;
        const Addr a    = args[0];
        try {
            if (code >= uint32_t(GLScalar::texture)) {
                if (!host.graphics) return Result::defer;
                // EGL is foreground-only. Vertex setup needs the allocation
                // index; other draws use only this lane's registers and TLB.
                if (code >= Graphics::streamBase) {
                    const auto&                  name = host.names.at(code - Graphics::streamBase);
                    std::unique_lock<std::mutex> lock;
                    if (name == "glVertexAttribPointer") lock = lockWhilePaired(heapMutex);
                    *out = host.graphics->stream(host, name, args);
                } else host.graphics->scalar(GLScalar(code), args);
                return Result::handled;
            }
            const auto op = Native(code);
            // Mappings stay frozen during Run. No fast callback needs both
            // the allocator index and scheduler state; new operations default
            // to serialized dispatch unless explicitly classified here.
            std::unique_lock<std::mutex> lock;
            switch (op) {
            case Native::allocate:
            case Native::alignedAllocation:
            case Native::duplicateString:
            case Native::release:
                lock = lockWhilePaired(heapMutex);
                break;
            case Native::findChar:
            case Native::getEnv:
            case Native::jniZero:
            case Native::jniIdentity:
            case Native::timeOfDay:
            case Native::clock:
            case Native::profiler:
            case Native::disconnected:
                break;
            default:
                lock = lockWhilePaired(callbackMutex);
                break;
            }
            switch (op) {
            case Native::findChar:
            case Native::duplicateString: {
                // Heap expansion belongs to the scheduler, not the JIT callback.
                // For long strings the regular ABI adapter handles the entire copy.
                char       value[256];
                const auto count = std::min<size_t>(sizeof(value), page - a % page);
                host.read(a, value, count);
                auto endOfText = static_cast<const char*>(std::memchr(value, 0, count));
                if (!endOfText) return Result::defer;
                if (op == Native::findChar) {
                    const auto* at =
                        static_cast<const char*>(std::memchr(value, int(args[1] & 255), size_t(endOfText - value) + 1));
                    *out = at ? a + (at - value) : 0;
                    break;
                }
                const auto bytes = size_t(endOfText - value) + 1;
                if (capacity(bytes) + 16 > host.end - host.top) return Result::defer;
                *out = host.allocate(bytes);
                host.write(*out, value, bytes);
                break;
            }
            case Native::semPost:
                if (!host.postSemaphore(a)) return Result::defer;
                if (host.yield) return Result::reschedule;
                break;
            case Native::getEnv:
                if (a != host.vm || args[1] < 0x1000000 || args[1] > heapBase - sizeof(Addr)) return Result::defer;
                host.put(args[1], host.env);
                break;
            case Native::jniIdentity:
            case Native::jniZero:
                if (a != host.env) return Result::defer;
                if (op == Native::jniIdentity) *out = args[1];
                break;
            case Native::semWait: {
                auto it = host.semaphores.find(a);
                if (it == host.semaphores.end() || it->second == 0) return Result::defer;
                --it->second;
                break;
            }
            case Native::alignedAllocation: {
                // A stack result and an already mapped heap need no scheduler
                // handoff. Defer before allocation if either could trigger a remap.
                const auto alignment = args[1], size = args[2];
                if (a < 0x1000000 || a > heapBase - sizeof(Addr) || alignment < sizeof(Addr)
                    || !std::has_single_bit(alignment) || alignment > (1u << 30) || size > imageLimit
                    || capacity(size) + std::max<Addr>(alignment, 16) > host.end - host.top)
                    return Result::defer;
                host.put(a, host.allocate(size, alignment));
                *out = 0;
                break;
            }
            case Native::allocate:
                // Heap growth maps new pages and must happen outside Run().
                if (a > imageLimit || capacity(a) + 16 > host.end - host.top) return Result::defer;
                *out = host.allocate(a);
                break;
            case Native::release:
                host.release(a);
                break;
            case Native::profiler:
                *out = host.profiler;
                break;
            case Native::disconnected:
                break;
            case Native::broadcast:
            case Native::signal:
                host.notifyCondition(a, op == Native::broadcast);
                if (host.yield) return Result::reschedule;
                break;
            case Native::timeOfDay:
            case Native::clock: {
                const bool timeval = op == Native::timeOfDay;
                if (timeval && args[1]) return Result::defer;
                const auto ptr = timeval ? a : args[1];
                if (ptr >= heapBase || ptr < 0x1000000 || ptr > heapBase - 16) return Result::defer;
                auto                stamp = host.gameTime.read() + (timeval || !a ? host.epoch : 0);
                std::array<Addr, 2> time{stamp / 1000000000, stamp % 1000000000};
                if (timeval) time[1] /= 1000;
                host.write(ptr, time.data(), sizeof time);
                break;
            }
            default:
                return Result::defer;
            }
            return Result::handled;
        } catch (...) {
            std::lock_guard lock(callbackMutex);
            host.fastError = std::current_exception();
            return Result::failed;
        }
    }
    Addr Host::trap(const string& name) {
        if (auto i = trapsByName.find(name); i != trapsByName.end()) return i->second;
        if (names.size() == slots.size()) throw std::runtime_error("too many imports");
        auto addr = traps + 8 * names.size();
        if (auto op = fast.find(name); op != fast.end()) slots[names.size()].op = op->second;
        if (auto i = nativeImports.find(name); i != nativeImports.end())
            slots[names.size()].reserved = uint32_t(i->second);
        if (auto gl = graphicsImports.find(name); gl != graphicsImports.end())
            slots[names.size()].reserved = uint32_t(gl->second);
        else if (Graphics::isStream(name)) slots[names.size()].reserved = Graphics::streamBase + uint32_t(names.size());
        names.push_back(name);
        trapsByName.emplace(name, addr);
        // Constant offline profiler results fit in a MOVZ + RET. Leave the
        // pointer on the callback path if it ever needs a second immediate.
        uint32_t first = 0xd4000001; // SVC #0
        if (name == "___tracy_connected" || name == "pthread_mutex_destroy") first = 0xd2800000;
        if (name == "_ZN5tracy11GetProfilerEv" && !(profiler & ~0xffff0000ull))
            first = 0xd2a00000 | (uint32_t(profiler >> 16) << 5);
        put<uint64_t>(addr, 0xd65f03c000000000ull | first);
        return addr;
    }

    string Host::imageDigest(View data) {
        unsigned char digest[32];
        if (BCryptHash(
                BCRYPT_SHA256_ALG_HANDLE,
                nullptr,
                0,
                const_cast<PUCHAR>(data.data()),
                static_cast<ULONG>(data.size()),
                digest,
                sizeof digest
            )
            < 0)
            throw std::runtime_error("cache identity unavailable");
        string hex;
        for (auto v : digest) hex += std::format("{:02x}", v);
        return hex;
    }
    void Host::registerImage(const string& name, Addr base, View data) {
        string key = std::format("native:{}:{:x}:{}", name, base, imageDigest(data));
        if (pgo) {
            pgo->profile.images.push_back({base, data.size(), std::move(key)});
            return;
        }
        check(nl_dyn_register(cpu.get(), key.c_str(), base, data.size()));
    }
    void Host::prepareTraces() {
        auto&  profile = pgo->profile;
        string manifest;
        for (const auto& r : profile.images) manifest += r.key + "\n";
        profile.identity = imageDigest({reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size()});
        string suffix;
        if (!pgo->sampler) {
            if (!profile.load(pgo->file))
                throw std::runtime_error("PGO profile missing, damaged or for another image; run --pgo train");
            suffix = (pgo->mode == PgoMode::use ? ":guided:" : ":warm:") + imageDigest(profile.bytes());
        }
        // Wait for the full manifest before registering a profile-specific
        // identity. A different layout must not reuse an ordinary trace.
        for (const auto& r : profile.images)
            check(nl_dyn_register(cpu.get(), (r.key + suffix).c_str(), r.base, r.size));
        if (pgo->sampler) return;
        std::vector<nldyn::TraceRequest> requests;
        for (const auto& s : profile.seeds)
            requests.push_back({s.pc, s.fpcr, pgo->mode == PgoMode::use && s.preferTaken() ? s.branch : 0});
        nldyn::PrimeStats result{};
        const auto        begin = std::chrono::steady_clock::now();
        check(nl_dyn_prime(cpu.get(), requests.data(), requests.size(), &result));
        const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        std::cout << std::format(
            "pgo={} seeds={} submitted={} compiled={} restored={} guided={} pending={} prepare_ms={:.2f}",
            pgo->mode == PgoMode::use ? "use" : "warm",
            requests.size(),
            result.submitted,
            result.compiled,
            result.restored,
            result.guided,
            result.pending,
            ms
        ) << std::endl;
    }

    void Host::saveTraining() {
        auto& profile = pgo->profile;
        pgo->sampler->collect(profile, [&](Addr pc) { return get<uint32_t>(pc); });
        if (!profile.save(pgo->file)) throw std::runtime_error("could not save PGO profile or no usable samples");
        auto preferred =
            std::count_if(profile.seeds.begin(), profile.seeds.end(), [](const auto& s) { return s.preferTaken(); });
        std::cout << "pgo=train samples=" << pgo->sampler->size() << " seeds=" << profile.seeds.size()
                  << " preferred=" << preferred << " (instrumented run; not a performance baseline)" << std::endl;
    }

    std::array<uint64_t, 6> Host::stats() {
        std::array<uint64_t, 6> out{};
        check(nl_dyn_stats(cpu.get(), out.data()));
        return out;
    }

    void Host::spawn(Addr entry, Addr arg) {
        if (threads.size() >= 32) throw std::runtime_error("guest thread limit");
        auto& t     = threads.emplace_back();
        Addr  stack = 0x20000000 + threads.size() * 0x800000;
        map(stack, 4 << 20, 3);
        t.state.sp      = stack + (4 << 20) - 256;
        t.state.pc      = entry;
        t.state.x[30]   = stop;
        t.state.tls     = alloc(page);
        t.state.x[0]    = arg;
        t.queries.id    = threads.size();
        t.queries.error = alloc(4);
    }

    bool Host::lock(Addr id, bool queue) { return locks.acquire(id, unsigned(current), queue); }
    void Host::wake(Thread& t) {
        t.wait = Thread::ready;
        // Re-enter schedule() promptly when a blocked game thread wakes, or
        // a solo foreground slice can now be paired with a ready worker.
        if (&t == &threads[0] || (worker && !worker->tid && (current == 1 || &t == &threads[1]) && parallelGameplay()))
            yield = true;
    }
    void Host::unlock(Addr id, size_t owner) {
        if (auto waiter = locks.release(id, unsigned(owner))) wake(threads[*waiter]);
    }
    bool Host::postSemaphore(Addr id) {
        auto it = semaphores.find(id);
        if (it == semaphores.end()) return false;
        for (auto& t : threads)
            if (t.wait == Thread::semaphore && t.key == id) {
                wake(t);
                return true;
            }
        if (it->second == INT32_MAX) return false;
        ++it->second;
        return true;
    }
    void Host::notifyCondition(Addr key, bool all) {
        for (auto& t : threads)
            if (t.wait == Thread::condition && t.key == key) {
                t.deadline = 0;
                wake(t);
                if (!all) break;
            }
    }
    void Host::schedule() {
        if (pendingUi) {
            if (!uiEntry || threads[0].wait != Thread::parked) throw std::runtime_error("UI thread unavailable");
            current       = 0;
            thread().wait = Thread::ready;
            state().pc    = uiEntry;
            state().x[30] = stop;
            state().x[0]  = env;
            state().x[1]  = activity;
            state().x[2]  = *pendingUi;
            pendingUi.reset();
            return;
        }
        for (;;) {
            const auto now  = gameTime.read();
            Addr       next = UINT64_MAX;
            for (auto& t : threads)
                if (t.deadline) {
                    if (t.deadline <= now) {
                        if (t.wait == Thread::condition) t.state.x[0] = 110;
                        t.deadline = 0;
                        t.wait     = Thread::ready;
                    } else next = std::min(next, t.deadline);
                }
            const auto count    = threads.size();
            const auto previous = current;
            for (size_t i = 1; i <= count; ++i) {
                size_t j = (previous + i) % count;
                auto&  t = threads[j];
                if (t.wait != Thread::ready) continue;
                current = j;
                if (!locks.reacquire(t.relock, unsigned(j), true)) {
                    t.wait = Thread::mutex;
                    t.key  = t.relock;
                    continue;
                }
                return;
            }
            if (next == UINT64_MAX) throw std::runtime_error("guest deadlock");
            if (!gameTime.realtime()) gameTime.advanceTo(next);
            else {
                if (graphics) graphics->checkWindow();
                std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<Addr>(next - now, 4000000)));
            }
        }
    }

    void Host::dispatchTrap() {
        if (state().pc < traps + 4 || state().pc > stop) throw std::runtime_error("unexpected guest trap");
        const auto& name = names.at((state().pc - traps - 4) / 8);
        try {
            state().x[0] = dispatch(name);
        } catch (const std::exception& e) {
            throw std::runtime_error(
                std::format(
                    "{} (tick={}, tid={}, LR={:#x}, args={:#x},{:#x},{:#x}) : {}",
                    name,
                    ticks,
                    current + 1,
                    state().x[30],
                    state().x[0],
                    state().x[1],
                    state().x[2],
                    e.what()
                )
            );
        }
    }
    // Use the same policy for pairing, wakeups and solo scheduling. Simply
    // stopping the auxiliary CPUs leaves their short quanta and wakeups active.
    bool Host::parallelGameplay() const {
        return worker && !uiCaller && !pendingUi && !editor.visible && controls.canPair(graphics->swaps)
            && (screen == "hud_screen" || screen == "in_game_play_screen");
    }

    // All lanes are stopped. Only take a lock for a thread we are about
    // to dispatch; a failed attempt leaves the scheduler's queue unchanged.
    bool Host::resumeForPair(size_t id) {
        auto& t = threads[id];
        if (t.wait != Thread::ready || !t.relock || !locks.reacquire(t.relock, unsigned(id), false)) return false;
        if (graphics->measuring) ++graphics->pairedRelocks;
        return true;
    }

    size_t Host::backgroundPartner(size_t skip, bool allowRelock) {
        // Preserve the existing order for already runnable work.
        for (size_t i = 2; i < threads.size(); ++i)
            if (i != skip && threads[i].canPair()) return i;
        if (allowRelock) {
            for (size_t i = 2; i < threads.size(); ++i)
                if (i != skip && resumeForPair(i)) return i;
        }
        return 0;
    }

    // Thread zero owns UI calls; thread one owns EGL. Respect the scheduler's
    // turn even when it picked a worker first.
    size_t Host::partner(bool allowRelock) {
        if (!current || !parallelGameplay() || !threads[current].canPair()) return 0;
        if (current == 1) return backgroundPartner(0, allowRelock);
        return threads[1].canPair() || (allowRelock && resumeForPair(1)) ? current : 0;
    }

    void Host::completeSlice(Lane& lane, Slice& slice) {
        auto& bg = threads[slice.tid];
        if (slice.event < 0) throw std::runtime_error(nl_dyn_error(lane.executor.cpu));
        if (bg.state.pc == stop) bg.wait = Thread::finished;
        else if (slice.event == 1) {
            current = slice.tid;
            dispatchTrap();
            if (bg.wait != Thread::ready) slice.budget = 0;
            current = 1;
        } else if (slice.event == nldyn::rescheduleEvent) slice.budget = 0;
        else if (slice.event != 0 && slice.event != 3) throw std::runtime_error("unexpected worker event");
    }

    int Host::runPrimary(nldyn::State& regs, uint64_t& budget, bool switched) noexcept {
        if (pgo && pgo->sampler && current == 1 && graphics->measuring)
            return pgo->sampler->run(cpu.get(), regs, budget, switched);
        if (hotspots && current == 1 && graphics->measuring) return hotspots->run(cpu.get(), regs, budget, switched);
        return nl_dyn_run(cpu.get(), &regs, &budget, switched);
    }

    void Host::reportHotspots() const {
        std::cout << "profile=jit primary_samples=" << hotspots->pcs.size() << " dropped=" << hotspots->dropped
                  << " (instrumented run; not a performance baseline)\n";
        using Hit = std::pair<uint64_t, Addr>;
        std::vector<Hit> hits;
        auto             print = [&](std::string_view label, bool imports) {
            const auto n = std::min<size_t>(hits.size(), 16);
            std::partial_sort(hits.begin(), hits.begin() + n, hits.end(), std::greater<Hit>{});
            for (size_t i = 0; i < n; ++i) {
                const auto [count, at] = hits[i];
                if (imports) std::cout << label << '=' << names.at(at) << " calls=" << count << '\n';
                else std::cout << std::format("{}={:#x} samples={}\n", label, at, count);
            }
            hits.clear();
        };
        for (Addr mask : {~Addr(0), ~(page - 1)}) {
            std::unordered_map<Addr, uint64_t> counts;
            for (Addr pc : hotspots->pcs) ++counts[pc & mask];
            for (auto [pc, count] : counts) hits.emplace_back(count, pc);
            print(mask == ~Addr(0) ? "guest_pc" : "guest_page", false);
        }
        for (size_t i = 0; i < names.size(); ++i)
            if (slots[i].calls) hits.emplace_back(slots[i].calls, i);
        print("fast_import", true);
    }

    int Host::runParallel(uint64_t& budget, Slice& second, Slice& third, bool switched) {
        auto&      foreground   = state();
        auto&      primary      = worker->executor;
        const bool triple       = third.tid && third.budget && threads[third.tid].canPair();
        const auto initial      = second.budget;
        const auto initialThird = third.budget;
        const bool measure      = graphics->measuring;
        const auto before       = FrameMeter::Clock::now();
        // Publish both identities before either callback can see the team.
        // Keep them stable until *all* register banks have been returned.
        worker->tid = second.tid;
        if (triple) extra->tid = third.tid;
        ++runs;
        primary.start(threads[second.tid].state, second.budget, switched);
        if (triple) {
            ++runs;
            extra->executor.start(threads[third.tid].state, third.budget, switched);
        }
        // Only register-only GL calls may continue while the peer runs.
        // Never enter general host dispatch or mutate mappings until it stops.
        const auto begin = FrameMeter::Clock::now();
        int        event = runPrimary(foreground, budget, switched);
        try {
            while (event == 1 && budget && (primary.busy() || (triple && extra->executor.busy()))
                   && foreground.pc >= traps + 4 && foreground.pc <= stop) {
                const auto& name = names.at((foreground.pc - traps - 4) / 8);
                if (!graphics->registerCommand(name, foreground)) break;
                foreground.x[0] = 0;
                ++runs;
                event = runPrimary(foreground, budget, false);
            }
        } catch (...) {
            // Publish the exception, but still join before unwinding the host.
            std::lock_guard lock(callbackMutex);
            fastError = std::current_exception();
        }
        const auto                  mainEnd = FrameMeter::Clock::now();
        FrameMeter::Clock::duration overlap{};
        if (triple) extra->executor.requestYield();
        second.event = primary.finish(second.budget, begin, mainEnd, overlap, true);
        if (triple) {
            FrameMeter::Clock::duration ignored{};
            third.event = extra->executor.finish(third.budget, begin, mainEnd, ignored, true);
            extra->tid  = 0;
        }
        worker->tid = 0;
        if (measure) {
            const auto joined      = FrameMeter::Clock::now();
            graphics->cpuTime     += joined - before;
            graphics->joinTime    += joined - mainEnd;
            graphics->overlapTime += overlap;
            ++graphics->pairedRuns;
            graphics->workerInsns += initial - second.budget;
            if (triple) {
                ++graphics->tripleRuns;
                graphics->thirdInsns += initialThird - third.budget;
            }
        }
        if (fastError) std::rethrow_exception(fastError);
        check(event);
        completeSlice(*worker, second);
        if (triple) completeSlice(*extra, third);
        return event;
    }

    void Host::run() {
        paused = false;
        for (unsigned slice = 0; slice < 32768; ++slice) {
            if (graphics) graphics->checkWindow();
            const auto scheduled = current;
            const bool warmed    = graphics && graphics->warmSwap && graphics->swaps >= graphics->warmSwap;
            const auto other     = partner(pairRelock && warmed);
            if (other) current = 1;
            // Extend the quantum only for paired gameplay. UI, loading and
            // solo slices keep their original scheduling deadlines. All lanes
            // can still stop at a trap or on a foreground yield.
            // The guest reports hud_screen before the hotbar and inventory
            // are usable. Don't change world-entry scheduling during warm-up.
            const bool playing = other && warmed;
            uint64_t   budget  = playing ? 1'000'000 : 500'000;
            Slice      second{other, budget};
            Slice      third{playing && extra ? backgroundPartner(other, pairRelock) : 0, budget};
            // A guest thread may migrate between executors at every turn.
            // Publish the immutable views before waking either worker.
            auto bind = [&](nldyn::Cpu* lane, size_t id) {
                auto& t = threads[id];
                nldyn::nl_dyn_bind_queries(lane, &t.state, &t.queries);
            };
            bind(cpu.get(), current);
            if (other) bind(worker->executor.cpu, other);
            if (third.tid) bind(extra->executor.cpu, third.tid);
            // If a worker is running alone, revisit foreground deadlines
            // promptly in play. Preserve long bulk-load slices at startup.
            if (current > 1 && ticks >= 180) budget = parallelGameplay() ? 120000 : 8000000;
            gameTime.slice();
            yield         = false;
            bool switched = true;
            while (budget && !yield && thread().wait == Thread::ready) {
                ++runs;
                int event;
                if (other && second.budget && threads[other].canPair() && parallelGameplay()) {
                    event = runParallel(budget, second, third, switched);
                } else {
                    const bool measure = graphics && graphics->measuring;
                    auto       before  = measure ? FrameMeter::Clock::now() : FrameMeter::Clock::time_point{};
                    event              = runPrimary(state(), budget, switched);
                    if (measure) graphics->cpuTime += FrameMeter::Clock::now() - before;
                }
                switched = false;
                if (fastError) std::rethrow_exception(fastError);
                check(event);
                if (event == nldyn::rescheduleEvent) break;
                if (state().pc == stop) {
                    if (!current) {
                        thread().wait = Thread::parked;
                        if (!uiCaller) return;
                        current       = std::exchange(uiCaller, 0);
                        thread().wait = Thread::ready;
                        break;
                    }
                    thread().wait = Thread::finished;
                    break;
                }
                if (event == 3) continue;
                if (!event) break;
                if (event != 1) throw std::runtime_error("unknown guest event");
                dispatchTrap();
            }
            if (paused) {
                cursor  = current;
                current = 0;
                return;
            }
            if (other) current = scheduled;
            schedule();
        }
        throw std::runtime_error("guest scheduling budget reached");
    }
    void Host::resume() {
        current = cursor;
        schedule();
        run();
    }
    Addr Host::call(Addr address, std::initializer_list<Addr> args, std::initializer_list<float> floats) {
        if (!address || args.size() > 32 || floats.size() > 8) throw std::runtime_error("invalid guest call");
        current       = 0;
        thread().wait = Thread::ready;
        state().sp    = 0x1800000 - 256;
        state().pc    = address;
        state().x[30] = stop;
        // AAPCS64 assigns separate register banks for GP and FP arguments.
        // Remaining GP arguments use eight-byte stack slots at the incoming SP.
        std::copy_n(args.begin(), std::min<size_t>(8, args.size()), state().x.begin());
        if (args.size() > 8) write(state().sp, args.begin() + 8, (args.size() - 8) * sizeof(Addr));
        unsigned i = 0;
        for (float f : floats) state().v[i++] = {std::bit_cast<uint32_t>(f), 0};
        run();
        return state().x[0];
    }
    Addr Host::pthreadCall(const string& name) {
        auto& x = state().x;
        Addr  a = x[0], b = x[1];
        if (name == "pthread_self" || name == "gettid") return current + 1;
        if (name == "pthread_equal") return a == b;
        if (name == "pthread_gettid_np") return a;
        if (name == "pthread_attr_destroy" || name == "pthread_attr_setstacksize" || name == "pthread_setname_np")
            return 0;
        if (name == "pthread_key_delete") {
            for (auto& t : threads) t.setSpecific(a, 0);
            return 0;
        }
        if (name == "pthread_create") {
            spawn(x[2], x[3]);
            put<Addr>(a, threads.size());
            return 0;
        }
        if (name == "pthread_once") {
            if (!get<uint32_t>(a)) {
                put<uint32_t>(a, 2);
                thread().returns.push_back(x[30]);
                x[30]      = trap("pthread_once_done");
                state().pc = b;
            }
            return 0;
        }
        if (name == "pthread_once_done") {
            if (thread().returns.empty()) throw std::runtime_error("unexpected pthread_once return");
            x[30] = thread().returns.back();
            thread().returns.pop_back();
            return 0;
        }
        if (name == "pthread_key_create") {
            put(a, nextKey++);
            return 0;
        }
        if (name == "pthread_setspecific") {
            thread().setSpecific(a, b);
            return 0;
        }
        if (name == "pthread_getspecific") return thread().specific(a);
        if (name == "pthread_mutex_lock" || name == "pthread_mutex_trylock") {
            if (!lock(a, name == "pthread_mutex_lock")) {
                if (name == "pthread_mutex_trylock") return 16;
                thread().wait = Thread::mutex;
                thread().key = thread().relock = a;
            }
            return 0;
        }
        if (name == "pthread_mutex_unlock") {
            unlock(a, current);
            return 0;
        }
        if (name == "pthread_detach" || name == "pthread_condattr_init" || name == "pthread_condattr_destroy"
            || name == "pthread_condattr_setclock" || name == "pthread_cond_destroy")
            return 0;
        if (name == "pthread_cond_wait" || name == "pthread_cond_timedwait") {
            if (name == "pthread_cond_timedwait") {
                auto tm           = get<std::array<Addr, 2>>(x[2]);
                Addr target       = tm[0] * 1000000000 + tm[1];
                thread().deadline = std::max<Addr>(1, target > epoch ? target - epoch : target);
            }
            unlock(b, current);
            thread().wait   = Thread::condition;
            thread().key    = a;
            thread().relock = b;
            return 0;
        }
        if (name == "pthread_cond_broadcast" || name == "pthread_cond_signal") {
            notifyCondition(a, name == "pthread_cond_broadcast");
            return 0;
        }
        if (name == "pthread_mutex_init" || name == "pthread_mutex_destroy" || name == "pthread_cond_init"
            || name == "pthread_mutexattr_init" || name == "pthread_mutexattr_settype"
            || name == "pthread_mutexattr_destroy" || name == "pthread_attr_init"
            || name == "pthread_attr_setdetachstate" || name == "pthread_rwlock_init" || name == "pthread_rwlock_rdlock"
            || name == "pthread_rwlock_wrlock" || name == "pthread_rwlock_unlock" || name == "pthread_rwlock_destroy")
            return 0;
        throw std::runtime_error("unsupported pthread call");
    }
    Addr Host::dispatch(const string& n) {
        auto& x = state().x;
        Addr  a = x[0], b = x[1], c = x[2], d = x[3];
        if (n.starts_with("gl") || n.starts_with("egl") || n == "dlsym") {
            if (!graphics) throw std::runtime_error("missing graphics backend");
            // An import from the second lane was deferred to the EGL owner.
            if (auto it = graphicsImports.find(n); it != graphicsImports.end()) {
                graphics->scalar(it->second, x.data());
                return 0;
            }
            if (Graphics::isStream(n)) return graphics->stream(*this, n, x.data());
            return graphics->dispatch(*this, n);
        }
        if (n.starts_with("jni:") || n.starts_with("vm:")) return java(n);
        if (n == "ndk:weak_lock" && guestWeakLock) {
            state().pc = guestWeakLock;
            return a;
        }
        if (n == "ndk:read_lock" || n == "ndk:read_unlock") {
            // The fast path did not change the state. Tail-call the original
            // implementation with its incoming LR, stack and this pointer.
            const Addr target = n == "ndk:read_lock" ? readers.lock : readers.unlock;
            if (!target) throw std::runtime_error("unbound NDK reader adapter");
            state().pc = target;
            return a;
        }
        if (n == "ndk:try_lock") return lock(a, false); // libc++ returns a bool, not pthread's errno.
        if (n.starts_with("pthread_") || n == "gettid") return pthreadCall(n);
        if (n == "memalign") return allocate(b, a);
        if (n == "malloc") return allocate(a);
        if (n == "free") {
            release(a);
            return 0;
        }
        if (n == "calloc") {
            if (a && b > imageLimit / a) throw std::runtime_error("calloc overflow");
            return allocate(a * b, 16, true);
        }
        if (n == "realloc") {
            if (!a) return allocate(b);
            if (!b) {
                release(a);
                return 0;
            }
            size_t old = sizes.at(a);
            if (capacity(old) == capacity(b)) {
                sizes[a] = b;
                return a;
            }
            auto  ptr = allocate(b);
            Bytes temp(std::min(b, old));
            read(a, temp.data(), temp.size());
            write(ptr, temp.data(), temp.size());
            release(a);
            return ptr;
        }
        if (n == "posix_memalign") {
            put(a, allocate(c, b));
            return 0;
        }
        if (n == "newlocale") return alloc(256);
        if (n == "uselocale") return UINT64_MAX;
        if (n == "__ctype_get_mb_cur_max") return 1;
        if (n == "mbtowc" || n == "mbrtowc") {
            if (!b) return 0;
            auto ch = get<uint8_t>(b);
            if (!c || ch > 127) return UINT64_MAX;
            if (a) put<uint32_t>(a, ch);
            return ch != 0;
        }
        if (n == "getauxval") return a == 6 ? page : a == 16 ? 3 : 0;
        if (n == "__system_property_get") {
            put<uint8_t>(b, 0);
            return 0;
        }
        if (n == "dl_iterate_phdr" || n == "phdr_next") return iterateHeaders(n == "dl_iterate_phdr");
        if (n == "syscall" && a == 270) {
            // The bionic unwinder reads its own stack through one local/remote
            // iovec pair. Resolve only the simulated PID and guest mappings.
            if (b != 1) return error(3);
            if (d != 1 || x[5] != 1 || x[6]) return error(22);
            std::vector<std::array<Addr, 3>> regions(nl_dyn_regions(cpu.get(), nullptr, 0));
            if (regions.empty()) return error(14);
            nl_dyn_regions(cpu.get(), regions.front().data(), regions.size());
            auto allowed = [&](Addr ptr, Addr len, unsigned mode) {
                for (const auto& [lo, hi, access] : regions)
                    if ((access & mode) && lo <= ptr && ptr <= hi && len - 1 <= hi - ptr) return true;
                return false;
            };
            using IoVec = std::array<Addr, 2>;
            if (!allowed(c, sizeof(IoVec), 1) || !allowed(x[4], sizeof(IoVec), 1)) return error(14);
            auto [dest, capacityBytes] = get<IoVec>(c);
            auto [src, length]         = get<IoVec>(x[4]);
            auto amount                = std::min(length, capacityBytes);
            if (!amount) return 0;
            if (amount > 1 << 20) return error(22);
            if (!allowed(src, amount, 1) || !allowed(dest, amount, 2)) return error(14);
            Bytes buf(amount);
            read(src, buf.data(), amount);
            write(dest, buf.data(), amount);
            return amount;
        }
        if (n == "syscall" && a == 178) return current + 1;
        if (n == "syscall" && a == 278) {
            if (d & ~3ull) return error(22);
            Bytes buf(std::min<Addr>(c, 65536));
            if (!buf.empty()
                && BCryptGenRandom(nullptr, buf.data(), ULONG(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
                throw std::runtime_error("entropy unavailable");
            write(b, buf.data(), buf.size());
            return buf.size();
        }
        if (n == "syscall") throw std::runtime_error(std::format("unsupported syscall {} ({:#x}, {:#x})", a, b, c));
        if (n == "getpagesize") return page;
        if (n == "getpid") return 1;
        if (n == "dlopen") {
            linkError = cstring("dynamic loading unavailable");
            return 0;
        }
        if (n == "dlerror") return std::exchange(linkError, 0);
        if (n == "__errno") return thread().queries.error;
        if (n == "clock_gettime") {
            Addr stamp = gameTime.read() + (a ? 0 : epoch);
            put<Addr>(b, stamp / 1000000000);
            put<Addr>(b + 8, stamp % 1000000000);
            return 0;
        }
        if (n == "time") {
            Addr stamp = (gameTime.read() + epoch) / 1000000000;
            if (a) put(a, stamp);
            return stamp;
        }
        if (n == "srand") {
            random.seed(uint32_t(a));
            return 0;
        }
        if (n == "rand") return random() & 0x7fffffff;
        if (n == "__cxa_atexit" || n == "sigaction" || n == "freelocale") return 0;
        if (n == "localeconv") {
            if (!locale) {
                locale   = alloc(96);
                auto dot = cstring(".");
                for (int i = 0; i < 10; i++) put(locale + 8 * i, dot + (i ? 1 : 0));
                write(locale + 80, Bytes(14, 127).data(), 14);
            }
            return locale;
        }
        if (n.starts_with("sem_")) {
            if (n == "sem_init") {
                if (b || c > INT32_MAX) return error(22);
                semaphores[a] = uint32_t(c);
                return 0;
            }
            if (!semaphores.contains(a)) return error(22);
            auto& count = semaphores.at(a);
            if (n == "sem_post") return postSemaphore(a) ? 0 : error(75);
            if (n == "sem_destroy") {
                semaphores.erase(a);
                return 0;
            }
            if (n == "sem_wait" || n == "sem_trywait") {
                if (count) {
                    --count;
                    return 0;
                }
                if (n == "sem_trywait") return error(11);
                thread().wait = Thread::semaphore;
                thread().key  = a;
                return 0;
            }
        }
        if (n == "__android_log_vprint" || n == "__android_log_print" || n == "__android_log_write") return 1;
        if (n == "sinf" || n == "cosf" || n == "sincosf" || n == "nextafterf") {
            auto f = std::bit_cast<float>(uint32_t(state().v[0][0]));
            if (n == "sincosf") {
                put<float>(a, std::sin(f));
                put<float>(b, std::cos(f));
                return 0;
            }
            auto result     = n == "sinf" ? std::sin(f)
                            : n == "cosf" ? std::cos(f)
                                          : std::nextafter(f, std::bit_cast<float>(uint32_t(state().v[1][0])));
            state().v[0][0] = std::bit_cast<uint32_t>(result);
            return 0;
        }
        if (n == "__strncpy_chk2" || n == "__strncpy_chk" || n == "strncpy") {
            if (c > 65536 || (n != "strncpy" && c > d)) throw std::runtime_error("strncpy bound");
            auto str = text(b, c);
            str.resize(c);
            write(a, str.data(), c);
            return a;
        }
        if (n == "strrchr" || n == "strchr") {
            auto s = text(a);
            s.push_back(0);
            auto at = n == "strrchr" ? s.rfind(char(b)) : s.find(char(b));
            return at == string::npos ? 0 : a + at;
        }
        if (n == "strlen" || n == "__strlen_chk") {
            auto len = text(a).size();
            if (n == "__strlen_chk" && len >= b) throw std::runtime_error("strlen bound");
            return len;
        }
        if (n == "strcmp" || n == "strncmp") {
            auto limit = n == "strncmp" ? c : 1 << 20;
            return text(a, limit).compare(text(b, limit));
        }
        if (n == "memcpy" || n == "memmove" || n == "memset" || n == "memcmp" || n == "memchr" || n == "__memcpy_chk"
            || n == "__memmove_chk" || n == "__memset_chk") {
            if (c > 128 << 20 || (n.starts_with("__") && c > d)) throw std::runtime_error("memory transfer bound");
            Bytes buf(c);
            if (n == "memcmp" || n == "memchr") {
                read(a, buf.data(), c);
                if (n == "memchr") {
                    auto i = std::find(buf.begin(), buf.end(), uint8_t(b));
                    return i == buf.end() ? 0 : a + (i - buf.begin());
                }
                Bytes second(c);
                read(b, second.data(), c);
                return std::memcmp(buf.data(), second.data(), c);
            }
            if (n.find("memset") != string::npos) std::fill(buf.begin(), buf.end(), uint8_t(b));
            else read(b, buf.data(), c);
            write(a, buf.data(), c);
            return a;
        }
        if (n == "open" || n == "__open_2") {
            auto   path = text(a);
            string data;
            if (path == "/proc/cpuinfo")
                data = "processor\t: 0\nFeatures\t: fp asimd\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU "
                       "variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 0\n\n";
            else if (
                path == "/sys/devices/system/cpu/online" || path == "/sys/devices/system/cpu/possible"
                || path == "/sys/devices/system/cpu/present"
            )
                data = "0\n";
            else if (path != "/dev/urandom") return ioCall(n);
            auto fd   = nextFd++;
            files[fd] = Bytes(data.begin(), data.end());
            if (path == "/dev/urandom") entropy.insert(fd);
            return fd;
        }
        if ((n == "read" || n == "__read_chk") && files.contains(int(a))) {
            if (n == "__read_chk" && c > d) throw std::runtime_error("read bound");
            if (entropy.contains(a)) {
                Bytes buf(std::min<Addr>(c, 65536));
                if (!buf.empty()
                    && BCryptGenRandom(nullptr, buf.data(), ULONG(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
                    throw std::runtime_error("entropy unavailable");
                write(b, buf.data(), buf.size());
                return buf.size();
            }
            auto& f    = files.at(int(a));
            auto  size = std::min(c, f.size());
            write(b, f.data(), size);
            f.erase(f.begin(), f.begin() + size);
            return size;
        }
        if (n == "close" && files.erase(int(a))) {
            entropy.erase(a);
            return 0;
        }
        if ((n == "stat" && text(a) == "/dev/urandom") || (n == "fstat" && entropy.contains(a))) {
            std::array<Addr, 16> st{2, 9, 0x1000021b6ull, 0, 0x109, 0, 0, 4096};
            write(b, st.data(), 128);
            return 0;
        }
        if (n == "pipe") {
            pipes[nextFd] = {};
            put(a, nextFd++);
            put(a + 4, nextFd++);
            return 0;
        }
        if (n == "ALooper_prepare" || n == "ALooper_forThread") return thread().state.tls + 1024;
        if (n == "ALooper_acquire" || n == "fcntl") return 0;
        if (n == "ALooper_addFd") {
            sources[b] = {a, c, d, x[4], x[5]};
            return 1;
        }
        if (n == "AConfiguration_new") return alloc(256);
        if (n == "AConfiguration_fromAssetManager") return 0;
        if (n == "AConfiguration_getLanguage" || n == "AConfiguration_getCountry") {
            write(b, n.ends_with("Language") ? "zh" : "CN", 2);
            return 0;
        }
        if (n == "AAssetManager_fromJava" && b == assets) return assets;
        if (n == "ANativeWindow_getFormat" && a == window) return 1;
        if (n == "ANativeWindow_getWidth" && a == window) return probing ? Presentation::canvasWidth : smokeWidth;
        if (n == "ANativeWindow_getHeight" && a == window) return probing ? Presentation::canvasHeight : smokeHeight;
        if (n == "ANativeWindow_lock" && a == window && !locked && !c) {
            if (!pixels) pixels = alloc(smokeWidth * smokeHeight * 4);
            std::array<uint32_t, 4> meta{smokeWidth, smokeHeight, smokeWidth, 1};
            write(b, meta.data(), 16);
            put(b + 16, pixels);
            locked = true;
            return 0;
        }
        if (n == "ANativeWindow_unlockAndPost" && a == window && locked) {
            frame.resize(smokeWidth * smokeHeight * 4);
            read(pixels, frame.data(), frame.size());
            locked = false;
            return 0;
        }
        if (n.starts_with("A") || n.starts_with("_ZN5tracy") || n == "___tracy_connected") return android(n);
        return libc(n);
    }
} // namespace apk

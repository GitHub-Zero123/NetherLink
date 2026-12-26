#pragma once
#include "apk.hpp"
#include "game_clock.hpp"
#include "guest_mutex.hpp"
#include "ndk_mutex.hpp"
#include "guest_worker.hpp"
#include "hotspots.hpp"
#include "trace_profile.hpp"
#include <mutex>
#include "storage.hpp"
#include "input.hpp"
#include "textbox.hpp"
#include "mappings.hpp"
#include "../cpu_api.hpp"
#include <chrono>
#include <exception>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <memory>
#include <random>
#include <tuple>
#include <utility>

namespace apk {
    class Graphics;
    using Symbols              = std::unordered_map<string, Addr>;
    constexpr Addr        page = 4096, traps = 0x100000, stop = 0x200000, heapBase = 0x40000000;
    constexpr int         smokeWidth = 320, smokeHeight = 180;
    constexpr string_view activityClass = "com/mojang/minecraftpe/MainActivity";
    struct Method {
        string type, name, signature;
    };

    class Host {
        static string imageDigest(View data);
        void          prepareTraces();
        NdkReaders    readers;
        Addr          guestWeakLock{};
        const bool    nativeWeakLock;
        struct Sort {
            Addr base, count, size, fn, lr, index = 1, lo = 0, hi = 1;
        };
        struct PhdrWalk {
            Addr   callback, opaque, lr;
            size_t next = 0;
        };
        struct Thread {
            std::optional<PhdrWalk> walk;
            nldyn::State            state{};
            enum Wait { ready, parked, condition, mutex, sleeping, finished, ui, io, semaphore } wait = ready;
            Addr                 key{}, relock{}, deadline{}, tm{};
            std::optional<Sort>  sort;
            std::array<Addr, 3>  poll{};
            std::vector<Addr>    returns;
            nldyn::ThreadQueries queries{};
            std::map<Addr, Addr> extra;
            bool                 canPair() const { return wait == ready && !relock; }
            Addr                 specific(Addr index) const {
                if (index < queries.local.size()) return queries.local[index];
                auto i = extra.find(index);
                return i == extra.end() ? 0 : i->second;
            }
            void setSpecific(Addr index, Addr value) {
                if (index < queries.local.size()) queries.local[index] = value;
                else if (value) extra[index] = value;
                else extra.erase(index);
            }
        };
        const unsigned laneLimit;
        struct Lane {
            Host&       host;
            GuestWorker executor;
            size_t      tid{};
            Lane(Host& owner, nldyn::Cpu* cpu, const PerformancePool& pool) : host(owner), executor(cpu, pool) {}
        };
        struct Slice {
            size_t   tid{};
            uint64_t budget{};
            int      event{};
        };
        std::mutex                   callbackMutex, heapMutex;
        std::unique_lock<std::mutex> lockWhilePaired(std::mutex& mutex);
        int                          runPrimary(nldyn::State& regs, uint64_t& budget, bool switched) noexcept;
        void                         enableWorkers();
        void                         dispatchTrap();
        bool                         parallelGameplay() const;
        bool                         resumeForPair(size_t id);
        size_t                       partner(bool allowRelock);
        size_t                       backgroundPartner(size_t skip, bool allowRelock);
        void                         completeSlice(Lane& lane, Slice& slice);
        int                          runParallel(uint64_t& budget, Slice& second, Slice& third, bool switched);
        nldyn::Cpu*                  activeCpu() const {
            if (worker && worker->tid) {
                if (worker->executor.executingHere()) return worker->executor.cpu;
                if (extra && extra->tid && extra->executor.executingHere()) return extra->executor.cpu;
            }
            return cpu.get();
        }
        static nldyn::FastResult workerImport(void*, uint32_t, const uint64_t*, uint64_t*) noexcept;
        nldyn::FastResult        invokeFast(size_t, uint32_t, const uint64_t*, uint64_t*) noexcept;
        nldyn::FastResult        invokeShared(uint32_t, const uint64_t*, uint64_t*) noexcept;
        uint64_t                 runs{};
        std::exception_ptr       fastError;
        static nldyn::FastResult fastImport(void*, uint32_t, const uint64_t*, uint64_t*) noexcept;
        std::vector<guest::Slot> slots;
        guest::Bridge            bridge;
        std::unique_ptr<nldyn::Cpu, decltype(&nldyn::nl_dyn_destroy)> cpu;
        std::optional<Lane>              worker, extra; // joined before their borrowed CPUs are destroyed
        Symbols                          trapsByName, classes;
        std::deque<string>               names;
        std::map<Addr, string>           objects, strings;
        std::map<Addr, Method>           ids;
        Addr                             top = heapBase, end = heapBase;
        std::unordered_map<Addr, size_t> sizes;
        // Recycle the allocation record with its address. Only live nodes
        // belong in sizes: client vertex bounds and double-free checks use it.
        std::unordered_map<size_t, std::vector<decltype(sizes)::node_type>> freeLists;
        std::deque<Thread>                                                  threads;
        GuestMutexes                                                        locks;
        std::unordered_map<int, Bytes>                                      files;
        uint32_t                                                            nextFd = 10, nextKey = 1;
        size_t                                                              current = 0;
        struct Registration {
            Addr loop, ident, events, callback, userdata;
        };
        std::map<Addr, Registration>                              sources;
        std::map<Addr, Bytes>                                     pipes;
        std::map<Addr, std::map<Addr, std::pair<uint32_t, Addr>>> watches;
        Addr                                                      epoll(Addr fd, Addr output, Addr count);
        std::map<Addr, Bytes>                                     arrays, keys, verifiers;
        Symbols                                                   singletons;
        std::map<Addr, Addr>                                      verifierKeys;
        std::map<Addr, nldyn::State>                              jumps;
        Mappings                                                  mappings;
        std::map<Addr, uint32_t>                                  semaphores;
        std::map<string, Addr>                                    environment;
        std::set<Addr>                                            entropy;
        Addr                                                      locale{};
        struct Stream {
            std::shared_ptr<File>  file;
            Addr                   offset{};
            bool                   append = false, eof = false;
            std::optional<uint8_t> pushed;
        };
        std::map<Addr, Stream>                                 streams;
        std::map<Addr, std::pair<std::vector<string>, size_t>> dirs;
        std::unique_ptr<Storage>                               storage;
        Addr                                                   ioCall(const string&);
        Addr                                                   libc(const string&);
        Addr                                                   android(const string&);
        Addr                                                   invoke(int, Addr, const Method&, Addr);
        Addr                                                   error(int nr, Addr value = UINT64_MAX);
        std::vector<Addr>                                      arguments(Addr va, size_t count);
        bool                                                   yield = false, paused = false;
        size_t                                                 cursor{}, uiCaller{};
        Addr                                                   start{}, uiEntry{}, sensor{};
        std::optional<Addr>                                    pendingUi;
        Addr                                                   singleton(const string& name);
        void                                                   resume();
        void                                                   lifecycle(const Symbols&, Addr);
        std::optional<uint32_t>                                signer;
        string                                                 deviceId;
        uint32_t                                               ticks{}, verified{};
        uint64_t                                               assetCount{};
        bool                                                   probing = false;
        Addr                                                   rpcEntry{}, rpcCallback{}, nextRequest{}, httpFailure{};
        unsigned                                               attempts{};
        enum class Stage { idle, probe, startWorld, level, hide, hud, frame, done };
        Stage             stage = Stage::idle;
        bool              ready = false;
        string            screen, levelId;
        Addr              tick();
        void              message(const string& data);
        void              reply(Addr receiver, const Method&, Addr va);
        void              later();
        std::string       report() const;
        std::vector<Addr> starts;
        friend class Graphics;
        Graphics*         graphics = nullptr;
        std::mt19937      random{1};
        GameClock         gameTime;
        Addr              epoch = 0;
        Addr              classLoader{}, config{}, linkError{}, profiler{}, window{}, pixels{};
        bool              locked = false;
        void              check(int result) const;
        std::vector<Addr> phdrs;
        Addr              iterateHeaders(bool startWalk);
        GameInput         controls;
        TextBox           editor;
        std::wstring      clipboard;
        Addr              textChanged{}, returnPressed{}, textMirror{};
        void              editing(bool visible);
        void              publishText();
        Addr              mirroredText();
        static unsigned   keyCharacter(int code, unsigned meta);
        void              processInput(Addr handle);
        void              sendInput(Addr handle, Input event);
        Addr              inputMethod(Addr, const Method&, Addr);
        void              setGameplay(bool active);
        Addr              dispatch(const string& name);
        Addr              pthreadCall(const string& name);
        Addr              java(const string& name);
        Addr              object(string name);
        Addr              clazz(const string& name);
        Addr              makeString(const string& s);
        Addr              table(const string& name, int count);
        Addr              argument(Addr va);
        Addr              allocate(size_t size, size_t align = 16, bool clear = false);
        void              release(Addr ptr);
        void              spawn(Addr pc, Addr arg);
        bool              lock(Addr id, bool queue = false);
        void              notifyCondition(Addr key, bool all);
        void              wake(Thread& t);
        void              unlock(Addr id, size_t owner);
        bool              postSemaphore(Addr id);
        void              schedule();
        Thread&           thread() { return threads.at(current); }
        nldyn::State&     state() { return thread().state; }
        void              run();

    public:
        explicit Host(
            Source& source, const wchar_t* cache = nullptr, unsigned lanes = 1, unsigned workers = 1,
            bool weakLock = false
        );
        Host(const Host&)                                                         = delete;
        Host&                                              operator=(const Host&) = delete;
        std::unique_ptr<Hotspots>                          hotspots;
        std::unique_ptr<PgoSession>                        pgo;
        void                                               saveTraining();
        void                                               reportHotspots() const;
        PerformancePool                                    performancePool;
        bool                                               pairRelock{};
        std::chrono::steady_clock::time_point              launchTime = std::chrono::steady_clock::now();
        Source&                                            source;
        Symbols                                            dataSymbols;
        std::map<std::tuple<string, string, string>, Addr> natives;
        Addr                                               env{}, vm{}, activity{}, assets{};
        size_t                                             relocations = 0, constructors = 0, libraryCount = 0;
        Bytes                                              frame;
        bool                                               caching;
        void                                               mount(std::unique_ptr<Storage> volume);
        void                                               map(Addr addr, size_t size, unsigned mode);
        void                                               read(Addr addr, void* out, size_t size) const;
        void                                               write(Addr addr, const void* in, size_t size);
        template <class T>
        T get(Addr addr) const {
            T t;
            read(addr, &t, sizeof(t));
            return t;
        }
        template <class T>
        void put(Addr addr, T v) {
            write(addr, &v, sizeof(v));
        }
        string  text(Addr addr, size_t max = 1 << 20) const;
        Addr    alloc(size_t size, size_t align = 16);
        Addr    cstring(const string& s);
        Addr    trap(const string& name);
        Addr    call(Addr address, std::initializer_list<Addr> args = {}, std::initializer_list<float> floats = {});
        void    registerImage(const string& name, Addr base, View bytes);
        Symbols load(const string& name, bool nativeReaders = false);
        bool    isProbe() const { return probing; }
        void    engine(
            bool      initActivity,
            Graphics* gl            = nullptr,
            unsigned  target        = 0,
            string    goal          = "",
            bool      nativeReaders = false
        );
        void                    render();
        std::array<uint64_t, 6> stats();
    };
} // namespace apk

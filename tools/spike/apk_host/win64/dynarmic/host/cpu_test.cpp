#include "../cpu_api.hpp"
#include "timing.hpp"
#include "game_clock.hpp"
#include "guest_mutex.hpp"
#include "guest_worker.hpp"
#include <thread>
#include <iostream>
#include <bit>
#include <memory>
#include <source_location>

namespace {
    using namespace nldyn;
    using Addr              = uint64_t;
    constexpr Addr     code = 0x10000, data = 0x20000, page = 4096;
    constexpr uint32_t svc = 0xd4000001, stop = 0xd4000021;
    void               check(bool ok, std::source_location loc = std::source_location::current()) {
        if (!ok) throw std::runtime_error("Win64 CPU regression at line " + std::to_string(loc.line()));
    }

    struct Test {
        std::array<guest::Slot, 2>                      slots{};
        guest::Bridge                                   bridge{code, slots.size(), slots.data(), nullptr, nullptr};
        std::unique_ptr<Cpu, decltype(&nl_dyn_destroy)> cpu;
        State                                           state{};
        Test(std::initializer_list<uint32_t> program)
        : cpu(nl_dyn_create(&bridge, code + 4 * (program.size() - 1), nullptr), nl_dyn_destroy) {
            check(cpu && nl_dyn_map(cpu.get(), code, page, 5, 0) == 0);
            check(nl_dyn_copy(cpu.get(), code, const_cast<uint32_t*>(program.begin()), program.size() * 4, true) == 0);
            state.pc = code;
        }
        int run() {
            uint64_t budget = 10000;
            auto     event  = nl_dyn_run(cpu.get(), &state, &budget, true);
            return event;
        }
        template <class T>
        void transfer(Addr p, T& bytes, bool write) {
            check(nl_dyn_copy(cpu.get(), p, &bytes, sizeof bytes, write) == 0);
        }
    };
    void pageAccess() {
        // ldp x3,x4,[x1]; stp x3,x4,[x2]; ldr x0,[x1]; str x0,[x2,#16]; svc #1
        Test t{0xa9401023, 0xa9001043, 0xf9400020, 0xf9000840, stop};
        for (unsigned i = 0; i < 3; i++) check(!nl_dyn_map(t.cpu.get(), data + i * page, page, 3, 0));
        std::array<Addr, 2> values{0xdeadbeef01234567, 0xabcdef1020304050};
        t.state.x[2] = data + page * 2;
        // Interior access, then a split load across two unrelated allocations.
        for (Addr src : {data + 8, data + page - 3}) {
            t.state.pc   = code;
            t.state.x[1] = src;
            t.transfer(src, values, true);
            check(t.run() == 2 && t.state.x[0] == values[0]);
            std::array<Addr, 3> out{};
            t.transfer(t.state.x[2], out, false);
            check(out[0] == values[0] && out[1] == values[1] && out[2] == values[0]);
            ++values[0];
        }
        // A high mmap must not alias its low 35 bits.
        auto high = data + (1ull << 36);
        check(!nl_dyn_map(t.cpu.get(), high, page, 3, 0));
        t.transfer(high, values, true);
        t.state.pc   = code;
        t.state.x[1] = high;
        check(t.run() == 2 && t.state.x[0] == values[0]);
        // Revoke write access to the previously cached destination.
        check(!nl_dyn_map(t.cpu.get(), data + 2 * page, page, 1, 2));
        t.state.pc = code;
        check(t.run() < 0 && std::string_view(nl_dyn_error(t.cpu.get())).starts_with("write"));
    }
    void remap() {
        Test t{0xf9400020, stop}; // ldr x0, [x1]; svc #1
        t.state.x[1] = data;
        check(!nl_dyn_map(t.cpu.get(), data, page, 3, 0));
        Addr value = 42;
        t.transfer(data, value, true);
        check(t.run() == 2 && t.state.x[0] == value);
        check(!nl_dyn_map(t.cpu.get(), data, page, 0, 1));
        check(nl_dyn_copy(t.cpu.get(), data, &value, sizeof value, false) < 0);
        check(!nl_dyn_map(t.cpu.get(), data, page, 1, 0));
        t.state.pc = code;
        check(t.run() == 2 && t.state.x[0] == 0);
        // The upper bits of an unmapped high address must not be silently discarded.
        t.state.x[1] = data + (1ull << 36);
        t.state.pc   = code;
        check(t.run() < 0 && std::string_view(nl_dyn_error(t.cpu.get())).starts_with("read"));
    }
    void callback() {
        Test t{svc, 0xd65f03c0, stop};
        t.slots[0].reserved = 1;
        t.state.x[0]        = 11;
        t.state.x[30]       = code + 8;
        bool pause          = true;
        nl_dyn_set_fast_call(t.cpu.get(), &pause, [](void* ctx, uint32_t op, const Addr* x, Addr* result) noexcept {
            *result = x[0] + op;
            return *static_cast<bool*>(ctx) ? FastResult::reschedule : FastResult::handled;
        });
        check(t.run() == rescheduleEvent && t.state.x[0] == 12 && t.state.pc == code + 4);
        check(t.run() == 2);
        pause      = false;
        t.state.pc = code;
        check(t.run() == 2 && t.state.x[0] == 13 && t.slots[0].calls == 2);
        std::array<uint64_t, 4> stats{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; stats[3] < 128; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < timeout);
            t.state.pc   = code;
            t.state.x[0] = 12;
            check(t.run() == 2 && t.state.x[0] == 13);
            nl_dyn_counters(t.cpu.get(), stats.data());
        }
        pause        = true;
        t.state.pc   = code;
        t.state.x[0] = 12;
        check(t.run() == rescheduleEvent && t.state.pc == code + 4 && t.state.x[0] == 13);
        const auto handled = t.slots[0].calls;
        // A slow path must see the original arguments, not an uncommitted result.
        nl_dyn_set_fast_call(t.cpu.get(), nullptr, [](void*, uint32_t, const Addr*, Addr* result) noexcept {
            *result = 0;
            return FastResult::defer;
        });
        t.state.pc = code;
        check(t.run() == 1 && t.state.pc == code + 4 && t.state.x[0] == 13 && t.slots[0].calls == handled);
        nl_dyn_set_fast_call(t.cpu.get(), nullptr, nullptr);
        t.state.pc = code;
        check(t.run() == 1 && t.state.x[0] == 13);
    }
    void nativeFloats() {
        // SVC slot 0; MOV X0,X2; SVC slot 1; stop. The second call must see V0
        // produced by the first even though we never returned to the host.
        Test t{svc, 0xaa0203e0, svc, stop};
        check(!nl_dyn_map(t.cpu.get(), data, page, 3, 0));
        t.slots[0].op   = guest::Operation::remainder_float;
        t.slots[1].op   = guest::Operation::sincos_float;
        t.state.x[2]    = data;
        t.state.x[1]    = data + 4;
        t.state.v[0][0] = std::bit_cast<uint32_t>(-7.25f);
        t.state.v[1][0] = std::bit_cast<uint32_t>(2.0f);
        check(t.run() == 2 && t.slots[0].calls == 1 && t.slots[1].calls == 1);
        check(t.state.v[0][0] == std::bit_cast<uint32_t>(-1.25f));
        std::array<float, 2> pair{};
        t.transfer(data, pair, false);
        check(pair[0] < -0.948f && pair[0] > -0.950f && pair[1] > 0.315f && pair[1] < 0.316f);
        t.slots[0].op   = guest::Operation::atan2_float;
        t.slots[1].op   = guest::Operation::sin_float;
        t.state.pc      = code;
        t.state.v[0][0] = std::bit_cast<uint32_t>(3.0f);
        t.state.v[1][0] = std::bit_cast<uint32_t>(4.0f);
        check(t.run() == 2);
        float result = std::bit_cast<float>(uint32_t(t.state.v[0][0]));
        check(result > 0.59999f && result < 0.60001f);
    }
    void branchBudget(uint32_t branch) {
        // cmp x0,#0; <branch> taken; add x3,x3,#1; b done; taken: add x4,x4,#1; done: svc #1
        Test                    t{0xf100001f, branch, 0x91000463, 0x14000002, 0x91000484, stop};
        std::array<uint64_t, 4> before{}, after{};
        unsigned                hot[2]{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; hot[0] < 32 || hot[1] < 32; i++) {
            if (i % 1024 == 0 && std::chrono::steady_clock::now() > timeout) break;
            auto bit     = i % 2;
            t.state.pc   = code;
            t.state.x[0] = bit;
            t.state.x[3] = t.state.x[4] = 0;
            nl_dyn_counters(t.cpu.get(), before.data());
            check(t.run() == 2);
            nl_dyn_counters(t.cpu.get(), after.data());
            check(t.state.x[3] == bit && t.state.x[4] == 1 - bit);
            check(after[0] - before[0] == 4 + bit);
            if (after[3] > before[3]) ++hot[bit];
        }
        // Require both paths to run after the asynchronous tier has kicked in.
        if (!hot[0] || !hot[1])
            std::cerr << "branch=" << branch << " hot=" << hot[0] << "," << hot[1] << " samples=" << after[2]
                      << " hits=" << after[3] << "\n";
        check(hot[0] && hot[1]);
    }
    void guardChain() {
        // Four TBZ instructions can branch straight to the final SVC.
        Test                    t{0x360000a0, 0x36080080, 0x36100060, 0x36180040, 0x91000442, stop};
        std::array<uint64_t, 4> stats{};
        unsigned                hot[5]{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; *std::min_element(hot, hot + 5) < 32; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < timeout);
            auto edge     = i % 5;
            t.state.x[0]  = (1u << edge) - 1;
            t.state.x[2]  = 0;
            t.state.pc    = code;
            auto previous = stats;
            check(t.run() == 2 && t.state.x[2] == (edge == 4));
            nl_dyn_counters(t.cpu.get(), stats.data());
            check(stats[0] - previous[0] == edge + 2);
            if (stats[3] > previous[3]) ++hot[edge];
        }
    }
    void directContinuation() {
        // cmp x0,#0; b.eq end; b second; brk; second: cmp x1,#2;
        // b.hi high; mov x2,#11; b end; high: mov x2,#22; end: svc #1.
        Test t{
            0xf100001f,
            0x54000100,
            0x14000002,
            0xd4200000,
            0xf100083f,
            0x54000068,
            0xd2800162,
            0x14000002,
            0xd28002c2,
            stop
        };
        auto                    until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::array<uint64_t, 4> counters{};
        unsigned                hits[3]{};
        for (unsigned i = 0; *std::min_element(hits, hits + 3) < 32; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < until);
            const auto path = i % 3;
            t.state.pc      = code;
            t.state.x[0]    = path;
            t.state.x[1]    = path + 1;
            t.state.x[2]    = 0;
            auto before     = counters;
            check(t.run() == 2);
            nl_dyn_counters(t.cpu.get(), counters.data());
            check(t.state.x[2] == path * 11);
            check(counters[0] - before[0] == (path == 0 ? 3 : path == 1 ? 8 : 7));
            if (counters[3] > before[3]) ++hits[path];
        }
    }
    void lastFlagWriter() {
        // Start at +8. The backwards HI edge leaves the current trace, so
        // its terminal must use the second CMP, not the earlier EQ guard.
        // add x2,x2,#1; b done; cmp x0,#0; b.eq done; cmp x1,#2;
        // b.hi start; add x2,x2,#2; done: svc #1
        Test t{0x91000442, 0x14000006, 0xf100001f, 0x54000080, 0xf100083f, 0x54ffff68, 0x91000842, stop};
        std::array<uint64_t, 4> stats{};
        unsigned                hits[4]{};
        auto                    until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; *std::min_element(hits, hits + 4) < 32; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < until);
            auto path    = i % 4;
            t.state.pc   = code + 8;
            t.state.x[0] = path;
            t.state.x[1] = path;
            t.state.x[2] = 0;
            auto before  = stats;
            check(t.run() == 2);
            nl_dyn_counters(t.cpu.get(), stats.data());
            check(t.state.x[2] == (path == 0 ? 0 : path == 3 ? 1 : 2));
            check((t.state.pstate & 0xf0000000u) == (path == 1 ? 0x80000000u : path == 3 ? 0x20000000u : 0x60000000u));
            check(stats[0] - before[0] == (path == 0 ? 3 : path == 3 ? 7 : 6));
            if (stats[3] > before[3]) ++hits[path];
        }
    }

    void guardedCall() {
        // cmp x0,#0; b.eq done; bl callee; add x2,x2,#1; b done
        // callee: add x2,x2,#2; ret; brk; done: svc #1.
        Test t{0xf100001f, 0x540000e0, 0x94000003, 0x91000442, 0x14000004, 0x91000842, 0xd65f03c0, 0xd4200000, stop};
        std::array<uint64_t, 4> previous{}, stats{};
        unsigned                hot[2]{};
        auto                    until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; std::min(hot[0], hot[1]) < 32; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < until);
            const auto call = i % 2;
            t.state.pc      = code;
            t.state.x[0]    = call;
            t.state.x[2] = t.state.x[30] = 0;
            check(t.run() == 2 && t.state.x[2] == 3 * call);
            check(t.state.x[30] == (call ? code + 12 : 0));
            nl_dyn_counters(t.cpu.get(), stats.data());
            check(stats[0] - previous[0] == (call ? 8 : 3));
            if (stats[3] > previous[3]) ++hot[call];
            previous = stats;
        }
    }
    void guardedUnsupported() {
        // A feature check skips CAS (not decoded by this pinned backend).
        // The skipped instruction must not prevent the branch from getting hot.
        Test                    t{0xb4000040, 0x88a07c41, stop};
        std::array<uint64_t, 4> s{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        unsigned                hits    = 0;
        for (unsigned i = 0; hits < 128; i++) {
            if (i % 1024 == 0 && std::chrono::steady_clock::now() > timeout) break;
            t.state.pc    = code;
            t.state.x[0]  = 0;
            auto previous = s;
            check(t.run() == 2);
            nl_dyn_counters(t.cpu.get(), s.data());
            check(s[0] - previous[0] == 2);
            if (s[3] > previous[3]) ++hits;
            else hits = 0;
        }
        check(hits == 128);
    }
    void gameClock() {
        using namespace std::chrono;
        using Clock = apk::GameClock::Clock;
        for (auto fps : {30, 48, 60, 120}) {
            apk::GameClock t(42);
            t.slice();
            check(t.read() == 500042);
            t.advanceTo(1000000);
            t.advanceTo(0);
            const auto base = t.read();
            check(base == 1000000);
            Clock::time_point start{};
            t.startRealtime(start);
            for (int i = 1; i <= fps; ++i) {
                t.slice();
                t.advanceTo(UINT64_MAX);
                auto delta = nanoseconds(1000000000ll * i / fps);
                check(t.at(start + delta) == base + delta.count());
            }
            t.startRealtime(start + 1s);
            check(t.at(start + 1500ms) == base + 1500000000);
        }
        // MRS x0, CNTPCT_EL0; MRS x1, CNTFRQ_EL0; SVC #1.
        Test t{0xd53be020, 0xd53be001, stop};
        nl_dyn_realtime(t.cpu.get());
        check(t.run() == 2);
        auto counter = t.state.x[0], rate = t.state.x[1];
        check(rate == 600000000);
        std::this_thread::sleep_for(5ms);
        nl_dyn_realtime(t.cpu.get());
        t.state.pc = code;
        check(t.run() == 2 && t.state.x[0] >= counter + rate / 250);
        std::array<uint64_t, 4> stats{};
        nl_dyn_counters(t.cpu.get(), stats.data());
        check(stats[0] == 6);
    }

    void loopBudget(uint32_t branch, unsigned n) {
        // subs x0,x0,#1; branch back; svc #1
        Test                    t{0xf1000400, branch, stop};
        std::array<uint64_t, 4> stats{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 1; stats[3] < 128; ++i) {
            if (i % 1024 == 0 && std::chrono::steady_clock::now() > timeout) break;
            t.state.pc   = code;
            t.state.x[0] = n;
            check(t.run() == 2 && t.state.x[0] == 0 && (t.state.pstate & 0xf0000000) == 0x60000000);
            nl_dyn_counters(t.cpu.get(), stats.data());
            check(stats[0] == i * (2 * n + 1));
        }
        check(stats[3] >= 128);
        // A hot linked edge must still stop exactly at budget exhaustion,
        // preserving both the branch decision and the guest flags.
        if (n > 2) {
            t.state.pc      = code;
            t.state.x[0]    = n;
            uint64_t budget = 4;
            check(nl_dyn_run(t.cpu.get(), &t.state, &budget, true) == 0 && !budget);
            check(t.state.pc == code && t.state.x[0] == n - 2);
            check(t.run() == 2 && t.state.x[0] == 0);
        }
    }
    void transfers() {
        Test t{svc, 0xd65f03c0, stop};
        check(!nl_dyn_map(t.cpu.get(), data, page * 2, 3, 0));
        auto call = [&](guest::Operation op, Addr a, Addr b, Addr n, Addr capacity = 0, int event = 2) {
            t.state.pc    = code;
            t.state.x[30] = code + 8;
            t.state.x[0]  = a;
            t.state.x[1]  = b;
            t.state.x[2]  = n;
            t.state.x[3]  = capacity;
            t.slots[0].op = op;
            check(t.run() == event);
            return t.state.x[0];
        };
        using enum guest::Operation;
        for (auto p : {data, data + page - 2}) {
            std::array<uint8_t, 5> buf{1, 2, 3, 4, 5};
            t.transfer(p, buf, true);
            check(call(copy, p + 1, p, 4) == p + 1);
            t.transfer(p, buf, false);
            check(buf == std::array<uint8_t, 5>{1, 1, 2, 3, 4});
            check(call(find, p, 3, 5) == p + 3 && call(find, p, 5, 5) == 0);
            check(call(compare, p, p + 1, 3) == UINT64_MAX);
            check(call(checked_fill, p, 8, 5, 5) == p);
            check(call(compare, p, p + 1, 3) == 0);
            check(call(checked_copy, p, p + 1, 4, 3, 1) == p);
        }
        check(!nl_dyn_map(t.cpu.get(), data, page, 1, 2));
        check(call(fill, data, 0, 1, 0, 1) == data);
    }
    void hotMemory() {
        // Force promotion before checking boundaries, permission changes and stale pages.
        // ldr x0,[x1,#8]; str x0,[x2,#8]; b +4; svc #1
        Test           t{0xf9400420, 0xf9000440, 0x14000001, stop};
        constexpr Addr limit = 1ull << 35;
        check(!nl_dyn_map(t.cpu.get(), data, 2 * page, 3, 0));
        check(!nl_dyn_map(t.cpu.get(), limit - page, page, 1, 0));
        check(!nl_dyn_map(t.cpu.get(), limit, page, 3, 0));
        Addr value = 0x87abcdef12345678;
        t.transfer(data, value, true);
        t.state.x[1] = data - 8;
        t.state.x[2] = data + page - 8;
        std::array<uint64_t, 4> stats{};
        auto                    timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; stats[3] < 128; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < timeout);
            t.state.pc = code;
            check(t.run() == 2 && t.state.x[0] == value);
            nl_dyn_counters(t.cpu.get(), stats.data());
        }
        // Unaligned read crosses the guard, then reuse the same address after unmap.
        t.transfer(limit - 3, value, true);
        t.state.x[1] = limit - 11;
        t.state.pc   = code;
        check(t.run() == 2 && t.state.x[0] == value);
        // Even a base inside the arena can have an effective address outside.
        t.transfer(limit, value, true);
        t.state.x[1] = limit - 8;
        t.state.pc   = code;
        check(t.run() == 2 && t.state.x[0] == value);
        check(!nl_dyn_map(t.cpu.get(), data, page, 3, 1));
        check(!nl_dyn_map(t.cpu.get(), data, page, 1, 0));
        t.state.x[1] = data - 8;
        t.state.pc   = code;
        check(t.run() == 2 && t.state.x[0] == 0);
        check(!nl_dyn_map(t.cpu.get(), data + page, page, 1, 2));
        t.state.pc = code;
        check(t.run() < 0 && std::string_view(nl_dyn_error(t.cpu.get())).starts_with("write"));
    }
    void mutexes() {
        apk::GuestMutexes m;
        constexpr Addr    a = 8, b = 4096; // collide after folding the page number
        check(m.acquire(a, 1) && m.acquire(b, 2) && m.acquire(a, 1));
        check(!m.acquire(a, 3) && !m.acquire(a, 31, true) && !m.acquire(a, 0, true));
        check(!m.acquire(b, 4, true) && !m.release(a, 1));
        check(m.release(a, 1) == 0);
        check(m.acquire(a, 0) && m.release(a, 0) == 31);
        check(m.release(b, 2) == 4);
        check(m.acquire(b, 4) && !m.release(b, 4));
        check(m.acquire(a, 31) && !m.release(a, 31));
        bool threw = false;
        try {
            m.release(a, 31);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw);
    }
    void pairedCallbacks() {
        Test  t{svc, 0xd65f03c0, stop};
        auto* root = t.cpu.get();
        auto* peer = nl_dyn_peer(root);
        check(peer);
        t.slots[0].reserved = 1;
        struct Context {
            Addr       tag;
            FastResult action;
        };
        Context main{11, FastResult::handled}, bg{37, FastResult::handled};
        auto    callback = [](void* raw, uint32_t, const Addr* args, Addr* out) noexcept {
            auto& ctx = *static_cast<Context*>(raw);
            *out      = args[0] + ctx.tag;
            return ctx.action;
        };
        nl_dyn_set_fast_call(root, &main, callback);
        nl_dyn_set_fast_call(peer, &bg, callback);
        apk::GuestWorker worker(peer);
        using Clock = std::chrono::steady_clock;
        Clock::duration overlap{};
        uint64_t        expectedCalls = 0;
        for (unsigned i = 0; i < 512; ++i) {
            if (i == 128 || i == 384) nl_dyn_count_imports(root, i == 384);
            bg.action = i % 3 == 0 ? FastResult::defer : i % 3 == 1 ? FastResult::reschedule : FastResult::handled;
            State first{}, second{};
            first.pc        = code;
            first.x[0]      = i;
            first.x[30]     = code + 8;
            second          = first;
            uint64_t budget = 10000, other = budget;
            worker.start(second, other, true);
            auto start = Clock::now();
            auto a     = nl_dyn_run(root, &first, &budget, true);
            auto b     = worker.finish(other, start, Clock::now(), overlap);
            check(a == 2 && first.x[0] == i + main.tag);
            check(b == (i % 3 == 0 ? 1 : i % 3 == 1 ? rescheduleEvent : 2));
            check(second.x[0] == i + (i % 3 == 0 ? 0 : bg.tag));
            check(second.pc == (i % 3 == 2 ? code + 8 : code + 4));
            if (i < 128 || i >= 384) expectedCalls += i % 3 == 0 ? 1 : 2;
            check(t.slots[0].calls == expectedCalls);
        }
    }
    void exclusiveFallbacks() {
        // Warm the same LDAXR/STLXR pair before switching to a high address
        // with identical low bits, then revoke write permission on the low page.
        Test           t{0xc85ffc22, 0x91000442, 0xc803fc22, 0x35ffffa3, stop};
        auto*          cpu  = t.cpu.get();
        constexpr Addr high = data + (1ull << 36);
        check(nl_dyn_peer(cpu) != nullptr);
        check(!nl_dyn_map(cpu, data, page, 3, 0) && !nl_dyn_map(cpu, high, page, 3, 0));
        std::array<uint64_t, 4> stats{};
        auto                    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        t.state.x[1]                     = data;
        Addr lowCount                    = 0;
        while (stats[3] < 128) {
            t.state.pc = code;
            check(t.run() == 2 && !t.state.x[3]);
            ++lowCount;
            if (lowCount % 1024 == 0) check(std::chrono::steady_clock::now() < deadline);
            nl_dyn_counters(cpu, stats.data());
        }
        t.state.pc   = code;
        t.state.x[1] = high;
        check(t.run() == 2 && !t.state.x[3]);
        Addr value{};
        t.transfer(high, value, false);
        check(value == 1);
        t.transfer(data, value, false);
        check(value == lowCount);
        check(!nl_dyn_map(cpu, data, page, 1, 2));
        t.state.pc   = code;
        t.state.x[1] = data;
        check(t.run() < 0);
        t.transfer(data, value, false);
        check(value == lowCount);
    }
    void corePools() {
        using Pool = apk::PerformancePool;
        check(Pool::from({}).ids.empty());
        // Six logical processors but only three physical cores.
        auto small = Pool::from({{10, 0, 0}, {11, 0, 0}, {12, 0, 1}, {13, 0, 1}, {14, 0, 2}, {15, 0, 2}});
        check(!small.split);
        // Core numbers may restart in another Windows processor group.
        auto split = Pool::from({{1, 1, 0}, {8, 0, 1}, {7, 0, 0}, {3, 1, 1}, {2, 0, 0}, {4, 1, 1}});
        check(split.split == 3 && split.ids == std::vector<unsigned long>{2, 7, 8, 1, 3, 4});
        auto odd = Pool::from({{1, 0, 1}, {2, 0, 2}, {3, 0, 3}, {4, 0, 4}, {5, 0, 5}});
        check(odd.split == 3 && odd.ids.size() == 5);
    }
    void boundedRendezvous() {
        // subs x0,x0,#1; b.ne retry; svc #1
        Test  t{0xf1000400, 0x54ffffe1, stop};
        auto* cpu = nl_dyn_peer(t.cpu.get());
        check(cpu != nullptr);
        apk::GuestWorker worker(cpu);
        using Clock = std::chrono::steady_clock;
        Clock::duration    overlap{};
        constexpr uint64_t iterations = 500000;
        State              state{};
        state.x[0]      = iterations;
        state.pc        = code;
        uint64_t budget = 4 * iterations;
        // Force a request to win the race with Run. The retry may consume
        // a short quantum only; the rest stays available at the next turn.
        nl_dyn_slice_yield(cpu, true);
        worker.start(state, budget, true);
        auto stamp = Clock::now();
        check(worker.finish(budget, stamp, stamp, overlap, true) == 0);
        check(budget == 4 * iterations && state.x[0] == iterations);
        worker.start(state, budget, false);
        check(worker.finish(budget, stamp, stamp, overlap, true) == 0);
        check(budget == 4 * iterations - 32000 && state.x[0] == iterations - 16000);
        int event = 0;
        for (unsigned round = 0; round < 128 && !event; ++round) {
            worker.start(state, budget, false);
            auto now = Clock::now();
            event    = worker.finish(budget, now, now, overlap, true);
        }
        if (!event) event = nl_dyn_run(cpu, &state, &budget, false);
        check(event == 2 && !state.x[0] && budget == 2 * iterations - 1);
        // A late request must not stop a subsequent, unrelated run.
        nl_dyn_slice_yield(cpu, true);
        nl_dyn_slice_yield(cpu, false);
        state.pc   = code;
        state.x[0] = 1;
        check(nl_dyn_run(cpu, &state, &budget, true) == 2 && state.x[0] == 0);
    }
    void pairedExecution() {
        // ldaxr x2,[x1]; add x2,x2,#1; stlxr w3,x2,[x1]; cbnz w3,retry
        // subs x0,x0,#1; b.ne retry; mrs x4,tpidr_el0; svc #1
        Test  t{0xc85ffc22, 0x91000442, 0xc803fc22, 0x35ffffa3, 0xf1000400, 0x54ffff61, 0xd53bd044, stop};
        auto* root = t.cpu.get();
        auto* peer = nl_dyn_peer(root);
        check(peer && peer == nl_dyn_peer(root) && !nl_dyn_peer(peer));
        check(!nl_dyn_map(root, data, page, 3, 0));
        nl_dyn_realtime(root);
        apk::GuestWorker worker(peer);
        using Clock = std::chrono::steady_clock;
        Clock::duration overlap{};
        State           secondary{};
        for (unsigned i = 0; i < 32; i++) {
            constexpr Addr count  = 500;
            uint64_t       budget = 1000000, secondBudget = budget;
            t.state.pc    = code;
            t.state.tls   = 0x1000;
            t.state.x[0]  = count;
            t.state.x[1]  = data;
            secondary     = t.state;
            secondary.tls = 0x2000;
            worker.start(secondary, secondBudget, true);
            auto begin  = Clock::now();
            int  result = nl_dyn_run(root, &t.state, &budget, true);
            int  other  = worker.finish(secondBudget, begin, Clock::now(), overlap);
            check(result == 2 && other == 2);
            check(t.state.x[4] == 0x1000 && secondary.x[4] == 0x2000);
            Addr total{};
            t.transfer(data, total, false);
            check(total == 2 * count * (i + 1));
        }
        // A mapping removed by the owning lane must not survive in either TLB.
        check(!nl_dyn_map(root, data, page, 0, 1));
        check(!nl_dyn_map(root, data, page, 3, 0));
        Addr v = 11;
        check(!nl_dyn_copy(peer, data, &v, sizeof v, false) && v == 0);
        std::array<uint64_t, 4> totals{}, other{};
        nl_dyn_counters(root, totals.data());
        nl_dyn_counters(peer, other.data());
        check(other[0] >= 32 * 500 * 6 && totals[0] >= other[0] + 32 * 500 * 6);
        // Replace hot guest instructions after both lanes are idle.
        uint32_t mov = 0xd2800544; // mov x4,#42
        t.transfer(code + 24, mov, true);
        for (auto* lane : {root, peer}) {
            State state{};
            state.pc        = code + 24;
            uint64_t budget = 1000;
            int      event  = nl_dyn_run(lane, &state, &budget, true);
            if (event == 3) event = nl_dyn_run(lane, &state, &budget, false);
            check(event == 2 && state.x[4] == 42);
        }
    }
    void frames() {
        using namespace std::chrono_literals;
        apk::GameplayMeter live(2);
        auto               base = apk::FrameMeter::Clock::time_point{};
        check(!live.record(base, 1280, 720, true));
        check(!live.record(base + 5ms, 1280, 720, true));
        check(!live.record(base + 1s, 1280, 720, false));
        check(!live.record(base + 2s, 1280, 720, true));
        check(!live.record(base + 3s, 1920, 1080, true));
        check(!live.record(base + 3s + 15ms, 1920, 1080, true));
        auto batch = live.record(base + 3s + 35ms, 1920, 1080, true);
        check(batch && batch->onBudgetPercent == 50 && batch->worst == 20);
        apk::FrameMeter eighty(2);
        eighty.start(base);
        eighty.sample(base + 12500us);
        eighty.sample(base + 25001us);
        auto e = eighty.summary();
        check(e.within80Percent == 50 && e.onBudgetPercent == 100 && eighty.summary(1).within80Percent == 0);
        apk::FrameMeter m(100);
        auto            stamp = apk::FrameMeter::Clock::time_point{};
        m.start(stamp);
        for (int i = 1; i <= 100; i++) m.sample(stamp += std::chrono::milliseconds(i));
        auto result = m.summary();
        check(result.p50 == 50 && result.p95 == 95 && result.p99 == 99 && result.worst == 100);
        check(result.fps > 19.8 && result.fps < 19.81 && result.onBudgetPercent == 16);
        auto tail = m.summary(50);
        check(tail.p50 == 75 && tail.p95 == 98 && tail.onBudgetPercent == 0);
    }
} // namespace
int main() {
    try {
        exclusiveFallbacks();
        pairedExecution();
        corePools();
        boundedRendezvous();
        pairedCallbacks();
        frames();
        gameClock();
        mutexes();
        loopBudget(0x54ffffe1, 8); // b.ne
        loopBudget(0xb5ffffe0, 8); // cbnz x0
        loopBudget(0x3707ffe0, 2); // tbnz w0,#0
        hotMemory();
        transfers();
        callback();
        pageAccess();
        remap();
        nativeFloats();
        guardChain();
        directContinuation();
        guardedCall();
        lastFlagWriter();
        guardedUnsupported();
        branchBudget(0xb4000060); // cbz x0,+12
        branchBudget(0x36000060); // tbz w0,#0,+12
        branchBudget(0x54000060); // b.eq +12
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

#include "../cpu_api.hpp"
#include "../atomic_add.hpp"
#include "../atomic_cas.hpp"
#include "timing.hpp"
#include "hotspots.hpp"
#include "trace_profile.hpp"
#include "game_clock.hpp"
#include "guest_mutex.hpp"
#include "ndk_mutex.hpp"
#include "guest_worker.hpp"
#include <thread>
#include <iostream>
#include <bit>
#include <memory>
#include <optional>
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
        Test(std::initializer_list<uint32_t> program, unsigned workers = 1)
        : cpu(workers == 1 ? nl_dyn_create(&bridge, code + 4 * (program.size() - 1), nullptr)
                           : nl_dyn_create_with_workers(&bridge, code + 4 * (program.size() - 1), nullptr, workers),
              nl_dyn_destroy) {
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
    void scalarWidths() {
        // LDR[B/H] W0,[X1]; STR[B/H] W0,[X2] and their 32/64-bit forms.
        for (unsigned size = 0; size < 4; ++size) {
            const auto width = 1u << size;
            Test       t{0x39400020u | (size << 30), 0x39000040u | (size << 30), stop};
            for (unsigned i = 0; i < 4; ++i) check(!nl_dyn_map(t.cpu.get(), data + i * page, page, 3, 0));
            for (auto offset : {page - width, page - 1}) {
                Addr value = 0xfedcba98765432ff, out = 0;
                t.state.pc   = code;
                t.state.x[1] = data + offset;
                t.state.x[2] = data + 2 * page + offset;
                t.transfer(t.state.x[1], value, true);
                t.transfer(t.state.x[2], out, true);
                check(t.run() == 2);
                t.transfer(t.state.x[2], out, false);
                check(t.state.x[0] == (value & (UINT64_MAX >> (64 - 8 * width))) && out == t.state.x[0]);
            }
        }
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
    void trainDirection(bool taken) {
        // cbz x0,+8; nop; br x1
        Test t{0xb4000040, 0xd503201f, 0xd61f0020, stop};
        t.state.x[0] = !taken;
        t.state.x[1] = code;
        apk::TraceSampler sampler;
        uint64_t          budget = 5000000;
        check(!sampler.run(t.cpu.get(), t.state, budget, true) && !budget);
        apk::TraceProfile profile;
        profile.images.push_back({code, 16, "fixture"});
        sampler.collect(profile, [&](Addr pc) {
            uint32_t word{};
            t.transfer(pc, word, false);
            return word;
        });
        check(profile.valid());
        auto hit = std::find_if(profile.seeds.begin(), profile.seeds.end(), [](auto& seed) { return seed.pc == code; });
        check(hit != profile.seeds.end() && hit->branch == 1 && hit->preferTaken() == taken);
        check(taken ? hit->taken >= 16 && !hit->fallthrough : hit->fallthrough >= 16 && !hit->taken);
    }
#ifdef NL_COUNTED_TRACES
    void primeBatch() {
        // Precompile more than one normal worker batch. Steering the first
        // CBZ must preserve both the hot target and the cold side exit.
        Test                          t{0xb4000060, 0x91000463, 0x14000002, 0x91000484, stop};
        auto*                         cpu = t.cpu.get();
        std::array<uint32_t, 5>       program{0xb4000060, 0x91000463, 0x14000002, 0x91000484, stop};
        std::array<TraceRequest, 128> requests{};
        for (unsigned i = 0; i < requests.size(); ++i) {
            const Addr pc = code + i * 32;
            t.transfer(pc, program, true);
            requests[i] = {pc, 0, i % 2 ? 0u : 1u};
        }
        PrimeStats result{};
        check(!nl_dyn_prime(cpu, requests.data(), requests.size(), &result));
        check(
            result.submitted == requests.size() && result.compiled == requests.size()
            && result.guided == requests.size() / 2 && !result.pending
        );
        check(t.run() == 2 && t.state.x[4] == 1 && !t.state.x[3]);
        check(nl_dyn_prime(cpu, requests.data(), requests.size(), &result) < 0);
        // Only change code past the initial conditional branch.
        uint32_t increment = 0x91000c84; // add x4,x4,#3
        t.transfer(code + 12, increment, true);
        t.state.pc = code;
        auto event = t.run();
        if (event == 3) event = t.run();
        check(event == 2 && t.state.x[4] == 4);
    }
#endif

    void branchBudget(uint32_t branch, bool guided = false) {
        // cmp x0,#0; <branch> taken; add x3,x3,#1; b done; taken: add x4,x4,#1; done: svc #1
        Test t{0xf100001f, branch, 0x91000463, 0x14000002, 0x91000484, stop};
        if (guided) {
            TraceRequest request{code, 0, 2};
            PrimeStats   prime{};
            check(!nl_dyn_prime(t.cpu.get(), &request, 1, &prime));
            check(prime.compiled == 1 && prime.guided == 1 && !prime.pending);
        }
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
        const Addr             tail = data + 2 * page - 4;
        std::array<uint8_t, 4> text{0x80, 'b', 'c', 0};
        t.transfer(tail, text, true);
        t.transfer(data + page - 1, text, true);
        check(call(length, tail, 0, 0) == 3 && call(length, data + page - 1, 0, 0) == 3);
        check(call(checked_length, tail, 4, 0) == 3);
        check(call(checked_length, tail, 3, 0, 0, 1) == tail);
        check(call(strings, tail, data + page - 1, 0) == 0);
        check(call(prefix, 0, 0, 0) == 0);
        text[0] = 0x7f;
        t.transfer(data + page + 10, text, true);
        check(call(strings, tail, data + page + 10, 0) == 1);
        text[0] = 0x80;
        text[2] = 'd';
        t.transfer(data + page + 10, text, true);
        check(call(prefix, tail, data + page + 10, 2) == 0);
        check(call(prefix, tail, data + page + 10, 3) == UINT64_MAX);
        check(call(strings, tail, data + page + 10, 0) == UINT64_MAX);
        text[3] = 'e';
        t.transfer(tail, text, true);
        check(call(prefix, tail, tail, 4) == 0);
        check(call(length, tail, 0, 0, 0, 1) == tail);
    }
    void parallelImports() {
        using enum guest::Operation;
        Test t{svc, stop};
        check(!nl_dyn_map(t.cpu.get(), data, 2 * page, 3, 0));
        constexpr Addr src = data + page - 4, dst = data + page + 8;
        auto           invoke = [&](guest::Operation op, Addr a, Addr b, Addr n, int expected = 2) {
            t.state.pc    = code;
            t.state.x[0]  = a;
            t.state.x[1]  = b;
            t.state.x[2]  = n;
            t.slots[0].op = op;
            check(t.run() == expected);
            return t.state.x[0];
        };
        std::array<char, 4> text{'a', 'b', 'a', 0};
        t.transfer(src, text, true);
        check(invoke(last_char, src, 'a', 0) == src + 2);
        check(invoke(last_char, src, 'x', 0) == 0);
        check(invoke(last_char, src, 0, 0) == src + 3);
        std::array<char, 6> out{};
        out.fill('?');
        t.transfer(dst, out, true);
        check(invoke(string_copy, dst, src, 0) == dst);
        t.transfer(dst, out, false);
        check(out == std::array<char, 6>{'a', 'b', 'a', 0, '?', '?'});
        check(invoke(padded_copy, dst, src, 6) == dst);
        t.transfer(dst, out, false);
        check(out == std::array<char, 6>{'a', 'b', 'a', 0, 0, 0});
        check(invoke(padded_copy, dst, 0, 0) == dst);
        // A split destination must defer without a partial store.
        invoke(padded_copy, src + 2, dst, 5, 1);
        t.transfer(src, text, false);
        check(text == std::array<char, 4>{'a', 'b', 'a', 0});
        text = {'-', '2', '.', '5'};
        t.transfer(src, text, true);
        invoke(parse_double, src, 0, 0, 1);
        invoke(string_copy, dst, src, 0, 1);
        check(invoke(padded_copy, dst, src, 4) == dst);
        invoke(parse_double, dst, 0, 0);
        check(std::bit_cast<double>(t.state.v[0][0]) == -2.5);
        t.state.v[1][0] = std::bit_cast<Addr>(2.0);
        invoke(remainder_double, 0, 0, 0);
        check(std::bit_cast<double>(t.state.v[0][0]) == -0.5);
        t.state.v[0][0] = std::bit_cast<uint32_t>(3.f);
        invoke(exp2_float, 0, 0, 0);
        check(t.state.v[0][0] == std::bit_cast<uint32_t>(8.f));
        t.state.v[0][0] = 0;
        invoke(exp_float, 0, 0, 0);
        check(t.state.v[0][0] == std::bit_cast<uint32_t>(1.f));
    }
    void hotMemory() {
        // Force promotion before checking boundaries, permission changes and stale pages.
        // ldr x0,[x1,#8]; str x0,[x2,#8]; b +4; svc #1
        Test           t({0xf9400420, 0xf9000440, 0x14000001, stop}, 2);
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
    void pairedRelock() {
        apk::GuestMutexes locks;
        constexpr Addr    a = 8, b = 4096; // same primary bucket
        Addr              first = a, second = a, collision = b;
        check(locks.acquire(a, 3));
        check(!locks.reacquire(first, 1, false) && first == a);
        check(locks.reacquire(collision, 2, false) && !collision);
        check(!locks.release(a, 3)); // speculative miss did not enqueue
        check(locks.reacquire(first, 1, false) && !first);
        check(locks.reacquire(first, 1, false)); // no recursive acquisition
        check(!locks.reacquire(second, 31, true) && second == a);
        check(locks.release(a, 1) == 31);
        check(locks.reacquire(second, 31, false) && !second);
        check(!locks.release(a, 31) && !locks.release(b, 2));
    }
    void fastMutexes() {
        using enum apk::GuestMutexes::Result;
        apk::GuestMutexes m;
        constexpr Addr    a = 8, b = 4096;
        for (bool paired : {false, true}) {
            check(m.fast(a, 1, false, paired) == success);
            check(m.fast(a, 1, false, paired) == success);
            check(m.fast(a, 2, false, paired) == busy && m.fast(a, 2, true, paired) == defer);
            check(m.fast(b, 3, false, paired) == defer && m.acquire(b, 3));
            check(!m.whileIdle(a, paired, []() noexcept { return true; }));
            check(!m.acquire(a, 2, true));
            check(m.fast(a, 1, true, paired) == success);
            check(m.fast(a, 1, true, paired) == defer && m.release(a, 1) == 2);
            check(m.fast(b, 1, false, paired) == defer);
            check(!m.whileIdle(b, paired, []() noexcept { return true; }));
            check(!m.release(b, 3));
            check(m.fast(a, 2, false, paired) == success && m.fast(a, 2, true, paired) == success);
        }
        // A simultaneous probe cannot see a partially updated entry.
        check(m.whileIdle(a, true, [&]() noexcept { return m.fast(a, 0, false, true) == defer; }));
        std::atomic<unsigned> inside{}, errors{}, count{};
        auto                  task = [&](unsigned id) {
            for (unsigned i = 0; i < 3000; ++i) {
                while (m.fast(a, id, false, true) != success) std::this_thread::yield();
                if (inside.fetch_add(1) != 0) ++errors;
                ++count;
                --inside;
                while (m.fast(a, id, true, true) != success) std::this_thread::yield();
            }
        };
        {
            std::jthread t1(task, 1), t2(task, 2);
            task(3);
        }
        check(!inside && !errors && count == 9000);
    }

    void ndkWeakLock(bool counted) {
        // Peer: LDAXR; BR X9; STLXR; end: SVC #1. Owner: SVC; RET to end.
        std::array<guest::Slot, queryNames.size() + 1> slots{};
        Test  t{0xc85ffc25, 0xd61f0120, 0xc806fc27, stop};
        auto* cpu = t.cpu.get();
        t.bridge = {queryBase, slots.size(), slots.data(), nullptr, nullptr};
        slots.back().op = guest::Operation::ndk_weak_lock;
        check(!nl_dyn_map(cpu, queryBase, page, 5, 0));
        std::array<uint32_t, 2> stub{svc, 0xd65f03c0};
        t.transfer(weakLockPc, stub, true);
        nl_dyn_count_imports(cpu, counted);
#ifdef NL_COUNTED_TRACES
        TraceRequest request{weakLockPc, 0, 0};
        PrimeStats   prime{};
        check(!nl_dyn_prime(cpu, &request, 1, &prime) && prime.compiled == 1);
#endif
        auto* peer = nl_dyn_peer(cpu);
        check(peer && !nl_dyn_map(cpu, data, page, 3, 0));
        auto promote = [&](Addr addr, int event, Addr result) {
            t.state.pc    = weakLockPc;
            t.state.x[0]  = addr;
            t.state.x[30] = code + 12;
            check(t.run() == event && t.state.x[0] == result && t.state.x[30] == code + 12);
            if (event == 1) check(t.state.pc == weakLockPc + 4);
        };
        Addr count{};
        auto verify = [&](Addr expected) {
            t.transfer(data + 8, count, false);
            check(count == expected);
        };
        // Same address with no binding must remain a regular SVC.
        slots.back().op = guest::Operation::fallback;
        promote(data, 1, data);
        verify(0);
        slots.back().op = guest::Operation::ndk_weak_lock;
        promote(data, 2, data); // zero represents one live owner
        verify(1);
        check(slots.back().calls == unsigned(counted));
        promote(data + 1, 1, data + 1);
        promote(0, 1, 0);
        promote(data + page - 8, 1, data + page - 8);
        promote(UINT64_MAX - 7, 1, UINT64_MAX - 7);
        verify(1);
        for (Addr before : {Addr(INT64_MAX), UINT64_MAX - 1, UINT64_MAX}) {
            t.transfer(data + 8, before, true);
            if (before == UINT64_MAX) promote(data, 2, 0);
            else promote(data, 1, data);
            verify(before);
        }
        // A promotion followed by restoring the old bits must break ST(L)XR.
        count = 3;
        t.transfer(data + 8, count, true);
        State bg{};
        bg.pc           = code;
        bg.x[1]         = data + 8;
        bg.x[7]         = 99;
        bg.x[9]         = code + 8;
        uint64_t budget = 2;
        check(!nl_dyn_run(peer, &bg, &budget, true) && !budget && bg.pc == code + 8);
        promote(data, 2, data);
        verify(4);
        count = 3;
        t.transfer(data + 8, count, true);
        budget = 100;
        check(nl_dyn_run(peer, &bg, &budget, false) == 2 && bg.x[6] == 1);
        verify(3);

        // Race promotion against the last release. The decremented count
        // and the peer's observed old count must agree with the return value.
        // LDAXR X2,[X1]; SUB X3,X2,#1; STLXR W5,X3,[X1]; CBNZ W5,retry; BR X9.
        std::array<uint32_t, 5> release{0xc85ffc22, 0xd1000443, 0xc805fc23, 0x35ffffa5, 0xd61f0120};
        t.transfer(code + 32, release, true);
        apk::GuestWorker worker(peer);
        using Clock = std::chrono::steady_clock;
        Clock::duration overlap{};
        for (unsigned i = 0; i < 256; ++i) {
            count = 0;
            t.transfer(data + 8, count, true);
            bg.pc         = code + 32;
            bg.x[9]       = code + 12;
            t.state.pc    = weakLockPc;
            t.state.x[0]  = data;
            t.state.x[30] = code + 12;
            budget        = 10000;
            worker.start(bg, budget, true);
            auto start = Clock::now();
            int  event = t.run();
            check(worker.finish(budget, start, Clock::now(), overlap) == 2);
            if (event == 1) {
                // Contention may defer without writing. A retry after the
                // release must see an expired object.
                check(t.state.x[0] == data && !bg.x[2]);
                promote(data, 2, 0);
            } else check(event == 2);
            check(bg.x[2] <= 1 && t.state.x[0] == (bg.x[2] ? data : 0));
            verify(bg.x[2] ? 0 : UINT64_MAX);
        }
        count = 3;
        t.transfer(data + 8, count, true);
        check(!nl_dyn_map(cpu, data, page, 1, 2));
        promote(data, 1, data);
        verify(3);
    }

    void ndkReaders() {
        using Reader = apk::NdkReaders;
        Test  t{svc, stop};
        auto* cpu = t.cpu.get();
        check(!nl_dyn_map(cpu, data, page, 3, 0));
        t.slots[0].reserved = 1;
        nl_dyn_set_fast_call(cpu, cpu, [](void* raw, uint32_t, const Addr* x, Addr* out) noexcept {
            if (!Reader::adjust(static_cast<Cpu*>(raw), x[0], x[1] != 0)) return FastResult::defer;
            *out = 0;
            return FastResult::handled;
        });
        auto test = [&](uint32_t before, bool release, bool handled, uint32_t expected) {
            t.transfer(data + Reader::stateOffset, before, true);
            t.state.pc   = code;
            t.state.x[0] = data;
            t.state.x[1] = release;
            check(t.run() == (handled ? 2 : 1) && t.state.x[0] == (handled ? 0 : data));
            uint32_t after{};
            t.transfer(data + Reader::stateOffset, after, false);
            check(after == expected);
        };
        test(0, false, true, 1);
        test(2, true, true, 1);
        test(0, true, false, 0);
        test(Reader::maxReaders - 1, false, true, Reader::maxReaders);
        for (uint32_t v : {Reader::maxReaders, 0x80000000u, 0x80000001u}) {
            test(v, true, false, v);
            test(v, false, false, v);
        }
        check(!nl_dyn_map(cpu, data, page, 1, 2));
        test(1, false, false, 1);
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
    void hotspotBudget() {
        Test          t{0xf1000400, 0x54ffffe1, stop}; // subs; b.ne; svc #1
        apk::Hotspots profile;
        t.state.x[0]    = 500000;
        uint64_t budget = 1100000;
        check(profile.run(t.cpu.get(), t.state, budget, true) == 2);
        check(budget == 99999 && !t.state.x[0] && !profile.dropped && profile.pcs.size() > 16);
        for (auto pc : profile.pcs) check(pc == code);
        Test trap{svc, stop};
        budget = 1000;
        check(profile.run(trap.cpu.get(), trap.state, budget, true) == 1 && budget == 999 && trap.state.pc == code + 4);
        check(profile.run(trap.cpu.get(), trap.state, budget, false) == 2 && budget == 998);
    }

    void atomicAddMatcher() {
        // mov x16,x0; ldaxr x0,[x1]; add x17,x0,x16; stlxr w15,x17,[x1]; cbnz w15,-12
        std::array<std::optional<uint32_t>, 5> words{0xaa0003f0, 0xc85ffc20, 0x8b100011, 0xc80ffc31, 0x35ffffaf};
        auto                                   op = AtomicAdd::match(words, 5);
        check(op && op->wide && op->saveAddend && op->oldValue == 0 && op->address == 1 && op->status == 15);
        auto retry = AtomicAdd::match(std::span(words).subspan(1), 4);
        check(retry && !retry->saveAddend && retry->sum == 17 && retry->addend == 16);
        check(!AtomicAdd::match(words, 4) && !AtomicAdd::match(words, 6));
        for (size_t i = 0; i < words.size(); ++i) {
            auto missing = words;
            missing[i].reset();
            check(!AtomicAdd::match(missing, 5));
        }
        for (auto [index, bits] : {std::pair{0, 1u}, {1, 31u}, {2, 1u << 10}, {3, 1u << 5}, {4, 1u << 5}, {4, 1u}}) {
            auto changed     = words;
            *changed[index] ^= bits;
            check(!AtomicAdd::match(changed, 5));
        }
        words[2] = 0x8b100001; // The sum clobbers the base before the store.
        words[3] = 0xc80ffc21;
        check(!AtomicAdd::match(words, 5));
    }

    void atomicAdd(bool wide) {
        // Exercise both ordering variants, carry out of W/X, the hot block's
        // exit budget and the checked fallback at the same translated PC.
        Test t{
            wide ? 0xaa0003f0u : 0x2a0003f0u,
            wide ? 0xc85ffc20u : 0x885f7c20u,
            wide ? 0x8b100011u : 0x0b100011u,
            wide ? 0xc80ffc31u : 0x880f7c31u,
            0x35ffffaf,
            stop
        };
        const Addr high = data + (1ull << 35);
        auto*      cpu  = t.cpu.get();
        check(!nl_dyn_map(cpu, data, page, 3, 0) && !nl_dyn_map(cpu, high, page, 3, 0));
        auto run = [&](Addr address) {
            Addr value = 0x76543210fffffffeull;
            t.transfer(address, value, true);
            t.state.pc     = code;
            t.state.pstate = 0x60000000;
            auto& x        = t.state.x;
            x[0]           = 0x89abcdef00000005ull;
            x[1]           = address;
            x[15] = x[16] = x[17] = UINT64_MAX;
            const Addr mask       = wide ? UINT64_MAX : UINT32_MAX;
            const auto delta      = x[0] & mask;
            const auto sum        = (value + delta) & mask;
            uint64_t   budget     = 5;
            check(nl_dyn_run(cpu, &t.state, &budget, true) == 0 && !budget && t.state.pc == code + 20);
            check(x[0] == (value & mask) && x[1] == address && !x[15] && x[16] == delta && x[17] == sum);
            check(t.state.pstate == 0x60000000);
            Addr out{};
            t.transfer(address, out, false);
            check(out == ((value & ~mask) | sum));
        };
        std::array<uint64_t, 4> counters{};
        auto                    limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; counters[3] < 32; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < limit);
            run(data);
            nl_dyn_counters(cpu, counters.data());
        }
        run(high);
        check(!nl_dyn_map(cpu, data, page, 1, 2));
        t.state.pc   = code;
        t.state.x[1] = data;
        check(t.run() < 0 && t.state.pc == code + 12);
    }

    void threadQueries() {
        constexpr Addr             end = queryBase + 8 * queryNames.size();
        std::array<guest::Slot, 4> slots{};
        for (unsigned i = 0; i < slots.size(); ++i) slots[i].reserved = i + 1;
        guest::Bridge                                   bridge{queryBase, slots.size(), slots.data(), nullptr, nullptr};
        std::unique_ptr<Cpu, decltype(&nl_dyn_destroy)> owner(nl_dyn_create(&bridge, end, nullptr), nl_dyn_destroy);
        auto*                                           cpu = owner.get();
        check(cpu && !nl_dyn_map(cpu, queryBase, page, 5, 0));
        constexpr uint32_t ret = 0xd65f03c0;
        uint32_t           stubs[]{svc, ret, svc, ret, svc, ret, svc, ret, stop};
        check(!nl_dyn_copy(cpu, queryBase, stubs, sizeof stubs, true));
        auto* peer = nl_dyn_peer(cpu);
        check(peer != nullptr);
        uint64_t callbacks = 0;
        auto     fallback  = [](void* context, uint32_t, const Addr*, Addr* out) noexcept {
            ++*static_cast<uint64_t*>(context);
            *out = 0xfeed;
            return FastResult::handled;
        };
        nl_dyn_set_fast_call(cpu, &callbacks, fallback);
        nl_dyn_set_fast_call(peer, &callbacks, fallback);
        nl_dyn_count_imports(cpu, false);
        State         first{}, second{};
        ThreadQueries a{7, 0x42000}, b{19, 0x53000};
        a.local.back() = 0xabc;
        b.local.back() = 0xdef;
        auto run       = [&](Cpu* lane, State& regs, unsigned index, Addr key = 63) {
            regs.pc         = queryBase + 8 * index;
            regs.x[0]       = key;
            regs.x[30]      = end;
            regs.tls        = 0x12345678;
            uint64_t budget = 50;
            check(nl_dyn_run(lane, &regs, &budget, true) == 2 && budget == 47 && regs.tls == 0x12345678);
            return regs.x[0];
        };
        nl_dyn_bind_queries(cpu, &first, &a);
        nl_dyn_bind_queries(peer, &second, &b);
#ifdef NL_COUNTED_TRACES
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (unsigned slot = 0; slot < 4; ++slot) {
            // The sentinel callback proves the optimized path actually ran.
            while (run(cpu, first, slot) == 0xfeed) check(std::chrono::steady_clock::now() < until);
            check(run(cpu, first, slot) == (slot == 1 ? a.local.back() : slot == 3 ? a.error : a.id));
            check(run(peer, second, slot) == (slot == 1 ? b.local.back() : slot == 3 ? b.error : b.id));
        }
        a.local.back() = 0;
        check(run(cpu, first, 1) == 0);
        nl_dyn_bind_queries(cpu, &second, &b);
        check(run(cpu, second, 1) == b.local.back());
        check(run(cpu, first, 0) == 0xfeed); // stale binding for a different State
#endif
        check(run(peer, second, 1, 64) == 0xfeed && run(peer, second, 1, UINT64_MAX) == 0xfeed);
        nl_dyn_bind_queries(peer, nullptr, nullptr);
        check(run(peer, second, 0) == 0xfeed);
        nl_dyn_bind_queries(cpu, &first, &a);
        nl_dyn_count_imports(cpu, true);
        check(run(cpu, first, 0) == 0xfeed && slots[0].calls == 1);
    }

    void atomicCasMatcher() {
        std::array<std::optional<uint32_t>, 6>
             words{0xaa0003f0, 0xc85ffc40, 0xeb10001f, 0x54000061, 0xc811fc41, 0x35ffff91};
        auto op = AtomicCas::match(words, 4);
        check(
            op && op->wide && op->saveExpected && op->address == 2 && op->expected == 16 && op->desired == 1
            && op->observed == 0 && op->status == 17
        );
        auto retry = AtomicCas::match(std::span(words).subspan(1), 3);
        check(retry && !retry->saveExpected);
        check(!AtomicCas::match(words, 3) && !AtomicCas::match(words, 5));
        check(!AtomicCas::match(std::span(words).first(5), 4));
        for (size_t i = 0; i < words.size(); ++i) {
            auto altered = words;
            altered[i].reset();
            check(!AtomicCas::match(altered, 4));
            altered      = words;
            *altered[i] ^= 0x20;
            check(!AtomicCas::match(altered, 4));
        }
        words[4] = 0xc811fc42; // desired value aliases the address
        check(!AtomicCas::match(words, 4));
        words[4] = 0xc811fc5f; // store zero requires separate handling
        check(!AtomicCas::match(words, 4));
    }

    void atomicCas(bool wide) {
        // mov r16,r0; ld[a]xr r0,[x2]; cmp r0,r16; b.ne done;
        // st[l]xr w17,r1,[x2]; cbnz w17,retry; done: svc #1
        Test t{
            wide ? 0xaa0003f0u : 0x2a0003f0u,
            wide ? 0xc85ffc40u : 0x885f7c40u,
            wide ? 0xeb10001fu : 0x6b10001fu,
            0x54000061,
            wide ? 0xc811fc41u : 0x88117c41u,
            0x35ffff91,
            stop
        };
        auto*      cpu  = t.cpu.get();
        auto*      peer = nl_dyn_peer(cpu);
        const Addr high = data + (1ull << 35);
        check(peer && !nl_dyn_map(cpu, data, page, 3, 0) && !nl_dyn_map(cpu, high, page, 3, 0));
        const Addr mask     = wide ? UINT64_MAX : UINT32_MAX;
        const Addr original = 0xabcdef1200000005ull, desired = 0x77123456abcd1234ull;
        auto       prepare = [&](Addr address, bool equal) {
            auto value = original;
            t.transfer(address, value, true);
            t.state.pc     = code;
            t.state.pstate = 0x90000000;
            auto& x        = t.state.x;
            x[0]           = original + !equal;
            x[1]           = desired;
            x[2]           = address;
            x[16] = x[17] = UINT64_MAX;
        };
        auto checkMemory = [&](Addr v) {
            Addr out{};
            t.transfer(t.state.x[2], out, false);
            check(out == ((original & ~mask) | (v & mask)));
        };
        auto run = [&](Addr addr, bool equal) {
            prepare(addr, equal);
            // Leave enough budget to enter the fast path on a comparison
            // miss. Its fallback executes the four-word prefix and stop SVC.
            uint64_t   budget = 6;
            const auto event  = nl_dyn_run(cpu, &t.state, &budget, true);
            check(event == (equal ? 0 : 2) && budget == (equal ? 0u : 1u) && t.state.pc == code + 24);
            const auto& x = t.state.x;
            check(x[0] == (original & mask) && x[16] == ((original + !equal) & mask));
            check(x[1] == desired && x[2] == addr && x[17] == (equal ? 0 : UINT64_MAX));
            check(t.state.pstate == (equal ? 0x60000000u : 0x80000000u));
            checkMemory(equal ? desired : original);
        };
        std::array<uint64_t, 4> stats{};
        auto                    until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (unsigned i = 0; stats[3] < 100; ++i) {
            if (i % 1024 == 0) check(std::chrono::steady_clock::now() < until);
            run(data, i % 2 == 0);
            nl_dyn_counters(cpu, stats.data());
        }
        run(data, true);
        run(data, false);
        run(high, true);

        // A scheduling boundary after CMP/B.NE must not commit the store.
        // A second lane storing even the same value breaks this reservation.
        prepare(data, true);
        uint64_t budget = 4;
        check(!nl_dyn_run(cpu, &t.state, &budget, true) && !budget && t.state.pc == code + 16);
        checkMemory(original);
        State other = t.state;
        other.pc    = code;
        other.x[1]  = original;
        budget      = 6;
        check(!nl_dyn_run(peer, &other, &budget, true) && !budget && !other.x[17]);
        budget = 2;
        check(!nl_dyn_run(cpu, &t.state, &budget, false) && t.state.pc == code + 4 && t.state.x[17] == 1);
        checkMemory(original);

        // The same hot PC must use the checked store after permission changes.
        prepare(data, true);
        check(!nl_dyn_map(cpu, data, page, 1, 2));
        check(t.run() < 0 && t.state.pc == code + 16);
        checkMemory(original);
        check(!nl_dyn_map(cpu, data, page, 3, 2));

        // Only change the two-word continuation beyond the original block.
        // The cached prefix must depend on the store's source register.
        uint32_t replacement = wide ? 0xc811fc43u : 0x88117c43u;
        t.transfer(code + 16, replacement, true);
        prepare(data, true);
        t.state.x[3] = 42;
        auto event   = t.run();
        if (event == 3) event = t.run();
        check(event == 2);
        checkMemory(42);
    }

    void atomicReservation() {
        // Worker: LDAXR X5,[X1]; BR X9; STLXR W6,X7,[X1].
        // Owner: a hot atomic add with a zero addend. A value-only CAS
        // would incorrectly let the worker store after this intervening write.
        Test  t{0xc85ffc22, 0x8b040043, 0xc805fc23, 0x35ffffa5, 0x14000004, 0xc85ffc25, 0xd61f0120, 0xc806fc27, stop};
        auto* cpu  = t.cpu.get();
        auto* peer = nl_dyn_peer(cpu);
        check(peer && !nl_dyn_map(cpu, data, page, 3, 0));
        std::array<uint64_t, 4> counters{};
        auto                    until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        t.state.x[1]                  = data;
        while (counters[3] < 128) {
            check(std::chrono::steady_clock::now() < until);
            t.state.pc = code;
            check(t.run() == 2 && !t.state.x[5]);
            nl_dyn_counters(cpu, counters.data());
        }
        for (bool interfere : {true, false}) {
            State bg{};
            bg.pc           = code + 20;
            bg.x[1]         = data;
            bg.x[7]         = 99;
            bg.x[9]         = code + 28;
            uint64_t budget = 2;
            check(nl_dyn_run(peer, &bg, &budget, true) == 0 && !budget && bg.pc == code + 28);
            if (interfere) {
                t.state.pc = code;
                check(t.run() == 2 && !t.state.x[5]);
            }
            budget = 100;
            check(nl_dyn_run(peer, &bg, &budget, false) == 2 && bg.x[6] == unsigned(interfere));
            Addr out{};
            t.transfer(data, out, false);
            check(out == (interfere ? 0u : 99u));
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
    void parallelExecution(unsigned lanes) {
        // ldaxr x2,[x1]; add x2,x2,#1; stlxr w3,x2,[x1]; cbnz w3,retry
        // subs x0,x0,#1; b.ne retry; mrs x4,tpidr_el0; svc #1
        Test  t{0xc85ffc22, 0x91000442, 0xc803fc22, 0x35ffffa3, 0xf1000400, 0x54ffff61, 0xd53bd044, stop};
        auto* root = t.cpu.get();
        check(!nl_dyn_peer_at(root, 0) && !nl_dyn_peer_at(root, 2) && !nl_dyn_peer_at(root, maxLanes));
        std::array<Cpu*, maxLanes>                            cpus{root, nl_dyn_peer(root)};
        std::array<std::optional<apk::GuestWorker>, maxLanes> workers;
        check(cpus[1] && cpus[1] == nl_dyn_peer_at(root, 1));
        for (unsigned i = 1; i < lanes; ++i) {
            cpus[i] = nl_dyn_peer_at(root, i);
            check(cpus[i] && cpus[i] != cpus[i - 1] && cpus[i] == nl_dyn_peer_at(root, i));
            check(!nl_dyn_peer(cpus[i]) && !nl_dyn_peer_at(cpus[i], 2));
            workers[i].emplace(cpus[i]);
        }
        check(!nl_dyn_map(root, data, page, 3, 0));
        nl_dyn_realtime(root);
        using Clock = std::chrono::steady_clock;
        Clock::duration overlap{};
        constexpr Addr  count = 500;
        for (unsigned round = 0; round < 32; ++round) {
            std::array<State, maxLanes>    states{};
            std::array<uint64_t, maxLanes> budgets{};
            std::array<int, maxLanes>      events{};
            for (unsigned i = 0; i < lanes; ++i) {
                budgets[i]     = 1000000;
                states[i].pc   = code;
                states[i].tls  = (i + 1) * 0x1000;
                states[i].x[0] = count;
                states[i].x[1] = data;
                if (i) workers[i]->start(states[i], budgets[i], true);
            }
            auto begin = Clock::now();
            events[0]  = nl_dyn_run(root, &states[0], &budgets[0], true);
            for (unsigned i = 1; i < lanes; ++i)
                events[i] = workers[i]->finish(budgets[i], begin, Clock::now(), overlap);
            for (unsigned i = 0; i < lanes; ++i) check(events[i] == 2 && states[i].x[4] == (i + 1) * 0x1000);
            Addr total{};
            t.transfer(data, total, false);
            check(total == lanes * count * (round + 1));
        }
        // Remapping and rewriting translated code must reach every lane.
        check(!nl_dyn_map(root, data, page, 0, 1));
        check(!nl_dyn_map(root, data, page, 3, 0));
        std::array<uint64_t, 4> totals{};
        nl_dyn_counters(root, totals.data());
        uint64_t secondary = 0;
        for (unsigned i = 1; i < lanes; ++i) {
            Addr v = 11;
            check(!nl_dyn_copy(cpus[i], data, &v, sizeof v, false) && v == 0);
            std::array<uint64_t, 4> other{};
            nl_dyn_counters(cpus[i], other.data());
            check(other[0] >= 32 * count * 6);
            secondary += other[0];
        }
        check(totals[0] >= secondary + 32 * count * 6);
        uint32_t mov = 0xd2800544; // mov x4,#42
        t.transfer(code + 24, mov, true);
        for (unsigned i = 0; i < lanes; ++i) {
            State state{};
            state.pc        = code + 24;
            uint64_t budget = 1000;
            int      event  = nl_dyn_run(cpus[i], &state, &budget, true);
            if (event == 3) event = nl_dyn_run(cpus[i], &state, &budget, false);
            check(event == 2 && state.x[4] == 42);
        }
    }
    void indirectBudget(bool prime) {
        // BLR X2; ADD X0,X0,#1; BR X3; ADD X0,X0,#2; RET;
        // RET X4; ADD X0,X0,#4; BR X3; SVC #1
        Test  t{0xd63f0040, 0x91000400, 0xd61f0060, 0x91000800, 0xd65f03c0,
                0xd65f0080, 0x91001000, 0xd61f0060, stop};
        auto* cpu = t.cpu.get();
#ifdef NL_COUNTED_TRACES
        if (prime) {
            std::vector<TraceRequest> requests;
            for (uint32_t fp : {0u, 0x07c80000u})
                for (unsigned offset : {0u, 4u, 12u, 20u, 24u, 32u}) requests.push_back({code + offset, fp});
            PrimeStats stats{};
            check(!nl_dyn_prime(cpu, requests.data(), requests.size(), &stats) && stats.compiled == requests.size());
        }
#else
        (void)prime;
#endif
        auto* peer = nl_dyn_peer(cpu);
        check(peer != nullptr);
        auto run = [&](Cpu* lane, uint64_t ticks, int expected, Addr pc, Addr value) {
            auto budget = ticks;
            int  event  = nl_dyn_run(lane, &t.state, &budget, false);
            if (event == 3) event = nl_dyn_run(lane, &t.state, &budget, false);
            check(event == expected && !budget && t.state.pc == pc && t.state.x[0] == value);
        };
        for (auto* lane : {cpu, peer}) {
            for (uint32_t fp : {0u, 0x07c80000u}) {
                t.state       = {};
                t.state.pc    = code;
                t.state.fpcr  = fp;
                t.state.x[2]  = code + 12;
                t.state.x[3]  = code + 32;
                t.state.x[4]  = (code + 24) | (0xabull << 56);
                // Stop exactly on each edge. Neither the RSB nor a private
                // dispatch hit may execute the next block on an empty slice.
                run(lane, 1, 0, code + 12, 0);
                check(t.state.x[30] == code + 4);
                run(lane, 2, 0, code + 4, 2);
                run(lane, 2, 0, code + 32, 3);
                run(lane, 1, 2, code + 32, 3);
                t.state.pc = code;
                run(lane, 6, 2, code + 32, 6);
                // Return to a tagged PC other than the predicted X30.
                t.state.pc   = code;
                t.state.x[2] = code + 20;
                run(lane, 5, 2, code + 32, 10);
                // Alternate targets at one unpredicted RET site. A private
                // hint must not hide a target change, even with the same tag.
                for (unsigned i = 0; i < 4; ++i) {
                    t.state.pc   = code + 20;
                    t.state.x[4] = (code + (i % 2 ? 24 : 32)) | (0xabull << 56);
                    run(lane, i % 2 ? 4 : 2, 2, code + 32, 10 + 4 * ((i + 1) / 2));
                }
                check(t.state.fpcr == fp);
            }
        }
        // The saved return cell belongs to an earlier code generation.
        t.state      = {};
        t.state.pc   = code;
        t.state.x[2] = code + 12;
        t.state.x[3] = code + 32;
        run(cpu, 1, 0, code + 12, 0);
        uint32_t add = 0x91002000; // ADD X0,X0,#8
        t.transfer(code + 4, add, true);
        run(cpu, 5, 2, code + 32, 10);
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
        guest::Bridge empty{};
        for (unsigned n : {0u, 5u}) check(!nl_dyn_create_with_workers(&empty, code, nullptr, n));
        hotspotBudget();
        threadQueries();
        indirectBudget(false);
        indirectBudget(true);
        atomicCasMatcher();
        atomicCas(false);
        atomicCas(true);
        atomicAddMatcher();
        atomicAdd(false);
        atomicAdd(true);
        atomicReservation();
        exclusiveFallbacks();
        parallelExecution(2);
        parallelExecution(3);
        corePools();
        boundedRendezvous();
        pairedCallbacks();
        frames();
        gameClock();
        mutexes();
        pairedRelock();
        fastMutexes();
        ndkWeakLock(true);
        ndkWeakLock(false);
        ndkReaders();
        loopBudget(0x54ffffe1, 8); // b.ne
        loopBudget(0xb5ffffe0, 8); // cbnz x0
        loopBudget(0x3707ffe0, 2); // tbnz w0,#0
        hotMemory();
        transfers();
        callback();
        pageAccess();
        scalarWidths();
        remap();
        nativeFloats();
        parallelImports();
        guardChain();
        directContinuation();
        guardedCall();
        lastFlagWriter();
        guardedUnsupported();
        trainDirection(false);
        trainDirection(true);
#ifdef NL_COUNTED_TRACES
        primeBatch();
        branchBudget(0xb4000060, true);
        branchBudget(0x36000060, true);
        branchBudget(0x54000060, true);
#endif
        branchBudget(0xb4000060); // cbz x0,+12
        branchBudget(0x36000060); // tbz w0,#0,+12
        branchBudget(0x54000060); // b.eq +12
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

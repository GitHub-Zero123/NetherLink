#include "../cpu_api.hpp"
#include "timing.hpp"
#include <iostream>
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
        // A slow path must see the original arguments, not an uncommitted result.
        nl_dyn_set_fast_call(t.cpu.get(), nullptr, [](void*, uint32_t, const Addr*, Addr* result) noexcept {
            *result = 0;
            return FastResult::defer;
        });
        t.state.pc = code;
        check(t.run() == 1 && t.state.x[0] == 13 && t.slots[0].calls == 2);
        nl_dyn_set_fast_call(t.cpu.get(), nullptr, nullptr);
        t.state.pc = code;
        check(t.run() == 1 && t.state.x[0] == 13);
    }
    void frames() {
        apk::FrameMeter m(100);
        auto            stamp = apk::FrameMeter::Clock::time_point{};
        m.start(stamp);
        for (int i = 1; i <= 100; i++) m.sample(stamp += std::chrono::milliseconds(i));
        auto result = m.summary();
        check(result.p50 == 50 && result.p95 == 95 && result.p99 == 99 && result.worst == 100);
        check(result.fps > 19.8 && result.fps < 19.81);
    }
} // namespace
int main() {
    try {
        frames();
        callback();
        pageAccess();
        remap();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

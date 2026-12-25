#include "storage.hpp"
#include "mappings.hpp"
#include <array>
#include <iostream>

namespace {
    void check(bool valid) {
        if (!valid) throw std::runtime_error("native APK host regression");
    }

    template <class F>
    void rejects(F fn) {
        try {
            fn();
        } catch (const std::runtime_error&) {
            return;
        }
        throw std::runtime_error("invalid archive accepted");
    }

    // Single raw-deflate ZIP entry "assets/a": "abc". No APK, Android SDK or interpreter required.
    void fixture(bool corrupt) {
        std::ofstream file("nl-archive-test.zip", std::ios::binary);
        auto          u16    = [&](uint16_t v) { file.write(reinterpret_cast<const char*>(&v), 2); };
        auto          u32    = [&](uint32_t v) { file.write(reinterpret_cast<const char*>(&v), 4); };
        auto          common = [&] {
            u16(20);
            u16(0);
            u16(8);
            u32(0);
            u32(corrupt ? 0 : 0x352441c2);
            u32(5);
            u32(3);
            u16(8);
            u16(0);
        };
        u32(0x04034b50);
        common();
        file.write("assets/a\x4b\x4c\x4a\x06\x00", 13);
        u32(0x02014b50);
        u16(20);
        common();
        u16(0);
        u16(0);
        u16(0);
        u32(0);
        u32(0);
        file.write("assets/a", 8);
        u32(0x06054b50);
        u32(0);
        u16(1);
        u16(1);
        u32(54);
        u32(43);
        u16(0);
        file.close();
        check(file.good());
    }
} // namespace

int main() {
    using namespace apk;
    try {
        // Large PROT_NONE reservations cost no backing memory. Splitting one with
        // MAP_FIXED must not free the adjacent reservations or lose protected data.
        Mappings mappings;
        using Change = std::array<Addr, 4>;
        std::vector<Change> calls;
        auto change = [&](Addr p, Addr length, unsigned mode, int op) { calls.push_back({p, length, mode, Addr(op)}); };
        auto p      = mappings.apply("mmap", 0, 1ull << 32, 0, 0x4022, change);
        check(p == Mappings::low && calls.empty());
        auto mid = p + 4096;
        check(mappings.apply("mmap", mid, 8192, 3, 0x32, change) == mid);
        check(calls.size() == 1 && calls.back() == Change{mid, 8192, 3, 0});
        mappings.apply("mprotect", mid, 4096, 0, 0, change);
        check(calls.back() == Change{mid, 4096, 0, 2});
        mappings.apply("mprotect", mid, 4096, 3, 0, change);
        check(calls.back() == Change{mid, 4096, 3, 2});
        mappings.apply("munmap", mid, 4096, 0, 0, change);
        check(calls.back() == Change{mid, 4096, 0, 1});
        rejects([&] { mappings.apply("mprotect", mid, 8192, 3, 0, change); });
        rejects([&] { mappings.apply("mmap", 4096, 4096, 3, 0x32, change); });
        rejects([&] { mappings.apply("mmap", 0, Mappings::limit, 3, 0x22, change); });
        check(calls.size() == 4);
        mappings.apply("munmap", p, 4096, 0, 0, change);
        check(calls.size() == 4);
        fixture(false);
        {
            Archive source("nl-archive-test.zip");
            check(source.size("assets/a") == 3 && source.read("assets/a", 3) == Bytes{'a', 'b', 'c'});
            rejects([&] { source.read("assets/a", 2); });
            rejects([&] { source.read("missing", 10); });
            auto fs = memoryStorage(source);
            check(normalize("data//./files/") == "/data/files");
            check(normalize("/data/files/../x").empty() && normalize("C:\\x").empty());
            check(!fs->create("/data/private", false) && !fs->create("/data/files/../x", false));
            check(!fs->create("/data/files/missing/x", true));
            check(fs->install("assets", "/data/files/pkg", true));
            check(fs->list("/data/files/pkg") == std::vector<string>{"a"});
            auto path = "/data/files/pkg/a";
            auto f    = fs->find(path);
            check(f && f->asset == "assets/a" && f->data.empty());
            check(!fs->rename(path, "/data/private") && !fs->rename("/data/files/pkg", "/data/files/pkg/sub"));
            check(fs->rename("/data/files/pkg", "/data/files/new"));
            check(!fs->find(path) && fs->find("/data/files/new/a") == f);
            check(fs->rename("/data/files/new", "/data/files/pkg"));
            check(!fs->remove("/data/files/pkg") && fs->remove(path) && fs->remove("/data/files/pkg"));
            check(!fs->find(path) && source.contains("assets/a"));
        }
        fixture(true);
        rejects([] {
            Archive source("nl-archive-test.zip");
            source.read("assets/a", 3);
        });
        std::ofstream("nl-archive-test.zip", std::ios::binary) << "bad";
        rejects([] { Archive source("nl-archive-test.zip"); });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

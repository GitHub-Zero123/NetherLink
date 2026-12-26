#include "runtime.hpp"
#include <functional>

namespace apk {
    namespace {
        // Only the Android little-endian ELF64/RELA subset used by the dev APK.
        struct Header {
            uint8_t  ident[16];
            uint16_t type, machine;
            uint32_t version;
            Addr     entry, phoff, shoff;
            uint32_t flags;
            uint16_t size, phsize, phnum, shsize, shnum, shnames;
        };
        struct Segment {
            uint32_t type, flags;
            Addr     off, va, pa, filesz, memsz, align;
        };
        struct Section {
            uint32_t name, type;
            Addr     flags, va, off, size;
            uint32_t link, info;
            Addr     align, stride;
        };
        struct Symbol {
            uint32_t name;
            uint8_t  info, other;
            uint16_t section;
            Addr     value, size;
        };
        struct Rela {
            Addr offset, info, addend;
        };
        static_assert(
            sizeof(Header) == 64 && sizeof(Segment) == 56 && sizeof(Section) == 64 && sizeof(Symbol) == 24
            && sizeof(Rela) == 24
        );

        string stringAt(View v, Addr pos) {
            if (pos >= v.size()) throw std::runtime_error("bad ELF string offset");
            auto s   = reinterpret_cast<const char*>(v.data() + pos);
            auto end = static_cast<const char*>(std::memchr(s, 0, v.size() - pos));
            if (!end) throw std::runtime_error("unterminated ELF string");
            return {s, end};
        }
        const string weakLockSymbol = "_ZNSt6__ndk119__shared_weak_count4lockEv";
        constexpr string_view weakLockProvider = "453c9ee212113de6ecf41f6d046b4bed72d7bbbba608e8197df195caea4a2b8a";

        struct Library {
            string               name;
            Addr                 base;
            std::vector<Segment> segments;
            std::vector<Addr>    ctors;
            std::vector<string>  needs;
            Symbols              exports;
            Bytes                bytes;
            View                 strings, symbols;
            Section              init{};
            std::vector<Section> relocs;
            Addr                 size = 0;

            Library(string id, Addr addr, Bytes contents)
            : name(std::move(id)),
              base(addr),
              bytes(std::move(contents)) {
                const auto h = field<Header>(bytes, 0);
                if (std::memcmp(
                        h.ident,
                        "\x7f"
                        "ELF\2\1",
                        6
                    )
                    || h.type != 3 || h.machine != 183 || h.phsize != sizeof(Segment) || h.shsize != sizeof(Section))
                    throw std::runtime_error("expected ARM64 shared object: " + name);
                auto programs = slice(bytes, h.phoff, h.phnum * sizeof(Segment));
                for (size_t i = 0; i < h.phnum; i++) {
                    auto seg = field<Segment>(programs, i * sizeof(Segment));
                    if (seg.type != 1 || !seg.memsz) continue;
                    if (seg.filesz > seg.memsz || seg.va >= imageLimit || seg.memsz > imageLimit - seg.va)
                        throw std::runtime_error("invalid PT_LOAD");
                    size = std::max(size, seg.va + seg.memsz);
                    segments.push_back(seg);
                }
                if (!size) throw std::runtime_error("no ELF load segments");
                auto sections = slice(bytes, h.shoff, h.shnum * sizeof(Section));
                auto section  = [&](size_t i) { return field<Section>(sections, i * sizeof(Section)); };
                auto data     = [&](Section s) { return slice(bytes, s.off, s.size); };
                auto names    = data(section(h.shnames));
                View dynamic;
                for (size_t i = 0; i < h.shnum; i++) {
                    auto s   = section(i);
                    auto key = stringAt(names, s.name);
                    if (key == ".dynstr") strings = data(s);
                    else if (key == ".dynsym") symbols = data(s);
                    else if (key == ".dynamic") dynamic = data(s);
                    else if (key == ".init_array") init = s;
                    else if (key == ".rela.dyn" || key == ".rela.plt") {
                        if (s.type != 4 || s.stride != sizeof(Rela) || s.size % sizeof(Rela))
                            throw std::runtime_error("expected ELF64 RELA");
                        relocs.push_back(s);
                    } else if (key.starts_with(".relr.") || key.starts_with(".android.rel") || key.starts_with(".rel."))
                        throw std::runtime_error("unsupported relocation section: " + key);
                }
                if (strings.empty() || symbols.empty() || dynamic.empty() || symbols.size() % sizeof(Symbol)
                    || dynamic.size() % 16)
                    throw std::runtime_error("incomplete ELF dynamic sections");
                for (size_t i = 0; i < dynamic.size(); i += 16) {
                    auto tag   = field<Addr>(dynamic, i);
                    auto value = field<Addr>(dynamic, i + 8);
                    if (!tag) break;
                    if (tag == 1) needs.push_back(stringAt(strings, value));
                    if (tag == 12 && value) ctors.push_back(base + value);
                }
                for (size_t i = 0; i < symbols.size(); i += sizeof(Symbol)) {
                    auto sym = field<Symbol>(symbols, i);
                    if (sym.section && (sym.info >> 4) && sym.name)
                        exports.emplace(stringAt(strings, sym.name), address(sym));
                }
            }
            Addr address(Symbol s) const { return s.section == 0xfff1 ? s.value : base + s.value; }

            void link(Host& host, const Symbols& global, Addr weakAdapter) {
                Bytes image(size);
                for (auto& s : segments) {
                    auto contents = slice(bytes, s.off, s.filesz);
                    std::copy(contents.begin(), contents.end(), image.begin() + s.va);
                }
                for (auto s : relocs) {
                    auto table = slice(bytes, s.off, s.size);
                    for (size_t i = 0; i < table.size(); i += sizeof(Rela)) {
                        auto rel   = field<Rela>(table, i);
                        auto kind  = uint32_t(rel.info);
                        Addr value = base;
                        if (kind != 1027) {
                            if (kind != 257 && kind != 1025 && kind != 1026)
                                throw std::runtime_error("unsupported AArch64 relocation " + std::to_string(kind));
                            auto sym   = field<Symbol>(symbols, (rel.info >> 32) * sizeof(Symbol));
                            auto label = stringAt(strings, sym.name);
                            if (host.isProbe()
                                && (label == "___tracy_connected" || label == "_ZN5tracy15StartupProfilerEv"
                                    || label == "_ZN5tracy11GetProfilerEv" || label == "_ZN5tracy16ShutdownProfilerEv"
                                    || label == "_ZN5tracy13SetThreadNameEPKc"
                                    || label == "_ZN5tracy21SetThreadNameWithHintEPKci"))
                                value = host.trap(label);
                            else if (sym.section) value = address(sym);
                            else {
                                auto it = global.find(label);
                                // Only imported calls, never local definitions, data
                                // relocations or pointers used for symbol identity.
                                if (weakAdapter && kind == 1026 && !rel.addend && label == weakLockSymbol)
                                    value = weakAdapter;
                                else if (it != global.end()) value = it->second;
                                else value = (sym.info >> 4) == 2 ? 0 : host.trap(label);
                            }
                        }
                        if (rel.offset > image.size() || image.size() - rel.offset < sizeof(Addr))
                            throw std::runtime_error("bad relocation offset");
                        value += rel.addend;
                        std::memcpy(image.data() + rel.offset, &value, sizeof(value));
                        ++host.relocations;
                    }
                }
                View array = slice(image, init.va, init.size);
                for (size_t i = 0; i < array.size(); i += 8) {
                    auto ptr = field<Addr>(array, i);
                    if (ptr && ptr != UINT64_MAX) ctors.push_back(ptr);
                }
                for (auto& s : segments) {
                    const auto     start  = s.va & ~(page - 1);
                    const auto     length = (s.va + s.memsz - start + page - 1) & ~(page - 1);
                    const unsigned mode   = ((s.flags & 4) >> 2) | (s.flags & 2) | ((s.flags & 1) << 2);
                    host.map(base + start, length, mode);
                    host.write(base + s.va, image.data() + s.va, s.memsz);
                    if (host.caching && (mode & 6) == 4)
                        host.registerImage(name, base + start, slice(image, start, s.va + s.memsz - start));
                }
                Bytes().swap(bytes);
                symbols = {};
                strings = {};
            }
        };
    } // namespace

    // Continue via a guest return trampoline, never recursively enter the CPU.
    Addr Host::iterateHeaders(bool startWalk) {
        auto& task = thread().walk;
        auto& x    = state().x;
        if (startWalk) {
            if (task || !x[0]) throw std::runtime_error("invalid nested ELF header walk");
            task = PhdrWalk{x[0], x[1], x[30]};
        } else if (!task) throw std::runtime_error("invalid ELF walk continuation");
        auto result = startWalk ? 0u : uint32_t(x[0]);
        if (result || task->next == phdrs.size()) {
            x[30] = task->lr;
            task.reset();
            return result;
        }
        x[30]      = trap("phdr_next");
        x[1]       = 64;
        x[2]       = task->opaque;
        state().pc = task->callback;
        return phdrs[task->next++];
    }

    Symbols Host::load(const string& library, bool nativeReaders) {
        const string                          prefix = "lib/arm64-v8a/";
        std::vector<std::unique_ptr<Library>> all;
        std::vector<Library*>                 order;
        std::function<void(const string&)>    visit = [&](const string& name) {
            for (auto& lib : all)
                if (lib->name == name) return;
            if (all.size() >= 48) throw std::runtime_error("too many APK libraries");
            auto  addr = 0x100000000ull + (all.size() << 30);
            auto* lib =
                all.emplace_back(std::make_unique<Library>(name, addr, source.read(prefix + name, imageLimit))).get();
            for (auto& dep : lib->needs)
                if (source.contains(prefix + dep)) visit(dep);
            order.push_back(lib);
        };
        visit(library);
        libraryCount    = all.size();
        Symbols exports = dataSymbols;
        for (auto& lib : all) exports.insert(lib->exports.begin(), lib->exports.end());
        // The Android libc++ mutex wrappers just call pthread on the first
        // field. Rebind only imports that resolved to that library, never a
        // definition supplied by the game or another DSO. Reader operations
        // additionally require a known layout and a matched lock/unlock pair.
        if (isProbe()) {
            for (const auto& lib : all)
                if (lib->name == "libc++_shared.so") {
                    auto resolvesHere = [&](const string& symbol) {
                        auto it = lib->exports.find(symbol);
                        return it != lib->exports.end() && it->second == exports.at(symbol);
                    };
                    auto bind = [&](const string& symbol, const char* adapter) {
                        if (resolvesHere(symbol)) exports.at(symbol) = trap(adapter);
                    };
                    for (string type : {"_ZNSt6__ndk15mutex", "_ZNSt6__ndk115recursive_mutex"}) {
                        bind(type + "4lockEv", "pthread_mutex_lock");
                        bind(type + "6unlockEv", "pthread_mutex_unlock");
                        bind(type + "8try_lockEv", "ndk:try_lock");
                    }
                    const string readLock   = "_ZNSt6__ndk118shared_timed_mutex11lock_sharedEv";
                    const string readUnlock = "_ZNSt6__ndk118shared_timed_mutex13unlock_sharedEv";
                    // A guest-supplied pthread implementation would not use
                    // our mutex slots, so it cannot share our reader fast path.
                    const bool nativeMutex =
                        !exports.contains("pthread_mutex_lock") && !exports.contains("pthread_mutex_unlock")
                        && !exports.contains("pthread_mutex_trylock") && !exports.contains("pthread_cond_wait")
                        && !exports.contains("pthread_cond_timedwait");
                    if (nativeReaders && nativeMutex && resolvesHere(readLock) && resolvesHere(readUnlock)
                        && imageDigest(lib->bytes) == NdkReaders::imageId) {
                        readers = {exports.at(readLock), exports.at(readUnlock)};
                        bind(readLock, "ndk:read_lock");
                        bind(readUnlock, "ndk:read_unlock");
                    }
                    bind("_ZNSt6__ndk16chrono12steady_clock3nowEv", "ndk:steady_clock");
                    bind("_ZNSt6__ndk16chrono12system_clock3nowEv", "ndk:system_clock");
                }
        }
        if (exports.contains("Java_com_xbox_httpclient_HttpClientRequest_OnRequestFailed"))
            httpFailure = exports.at("Java_com_xbox_httpclient_HttpClientRequest_OnRequestFailed");
        // Build bionic LP64 dl_phdr_info records from guest ELF metadata only.
        // dl_iterate_phdr must never expose Win32 modules or host addresses.
        for (const auto& lib : all) {
            auto header = field<Header>(lib->bytes, 0);
            auto length = size_t(header.phnum) * sizeof(Segment);
            Addr table  = 0;
            for (auto& seg : lib->segments) {
                if (seg.off <= header.phoff && length <= seg.filesz && header.phoff - seg.off <= seg.filesz - length) {
                    table = lib->base + seg.va + (header.phoff - seg.off);
                    break;
                }
            }
            if (!table && length) {
                auto bytes = slice(lib->bytes, header.phoff, length);
                table      = alloc(length);
                write(table, bytes.data(), length);
            }
            std::array<Addr, 8> info{lib->base, cstring(lib->name), table, header.phnum, libraryCount, 0, 0, 0};
            auto                ref = alloc(sizeof info);
            write(ref, info.data(), sizeof info);
            phdrs.push_back(ref);
        }
        // This APK resolves the libc++ weak promotion to a copy exported
        // by PlayFab, not libc++_shared. Check the actual winning definition.
        Addr weakAdapter = 0;
        if (isProbe() && nativeWeakLock) {
            for (const auto& lib : all) {
                if (lib->name != "libPlayFabMultiplayer.so") continue;
                auto it = lib->exports.find(weakLockSymbol);
                if (it == lib->exports.end() || exports.at(weakLockSymbol) != it->second
                    || imageDigest(lib->bytes) != weakLockProvider)
                    continue;
                guestWeakLock = it->second;
                weakAdapter   = trap("ndk:weak_lock");
                slots[(weakAdapter - traps) / 8].op = guest::Operation::ndk_weak_lock;
            }
        }
        for (auto* lib : order) lib->link(*this, exports, weakAdapter);
        if (pgo) prepareTraces();
        for (auto* lib : order) {
            for (auto fn : lib->ctors) {
                try {
                    call(fn);
                } catch (const std::exception& e) {
                    throw std::runtime_error(lib->name + " init " + std::to_string(constructors) + ": " + e.what());
                }
                ++constructors;
            }
        }
        return std::move(all.front()->exports);
    }
} // namespace apk

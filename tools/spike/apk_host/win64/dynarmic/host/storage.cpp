#include "runtime.hpp"
namespace apk {
    void Host::mount(std::unique_ptr<Storage> volume) {
        if (!volume || !streams.empty() || !dirs.empty()) throw std::runtime_error("invalid mount or open files");
        storage = std::move(volume);
    }
    Addr Host::error(int nr, Addr value) {
        put<int>(thread().queries.error, nr);
        return value;
    }

    Addr Host::epoll(Addr fd, Addr dest, Addr count) {
        Addr found = 0;
        // Virtual epoll descriptors start at 10. Zero denotes a pollfd array,
        // so the same wakeup path can recheck both types on a pipe write.
        if (!fd) {
            for (Addr i = 0; i < count; ++i) {
                auto     p        = dest + 8 * i;
                auto     sourceFd = get<int32_t>(p);
                auto     events   = get<uint16_t>(p + 4);
                uint16_t mask     = 0;
                if (sourceFd >= 0) {
                    if (pipes.contains(sourceFd)) mask = pipes.at(sourceFd).empty() ? 0 : events & 1;
                    else if (pipes.contains(Addr(sourceFd) - 1)) mask = events & 4;
                    else mask = 32;
                }
                put(p + 6, mask);
                found += mask != 0;
            }
            return found;
        }
        for (auto& [p, entry] : watches.at(fd)) {
            auto [mask, token] = entry;
            uint32_t events    = pipes.contains(p) ? (pipes.at(p).empty() ? 0 : mask & 1) : mask & 4;
            if (!events || found >= count) continue;
            put<Addr>(dest + 16 * found, events);
            put<Addr>(dest + 16 * found + 8, token);
            ++found;
        }
        return found;
    }

    Addr Host::android(const string& n) {
        auto& x = state().x;
        Addr  a = x[0], b = x[1], c = x[2], d = x[3];
        if (n == "_ZN5tracy11GetProfilerEv") return profiler;
        if (n == "___tracy_connected" || n == "_ZN5tracy15StartupProfilerEv" || n == "_ZN5tracy16ShutdownProfilerEv"
            || n == "_ZN5tracy13SetThreadNameEPKc" || n == "_ZN5tracy21SetThreadNameWithHintEPKci")
            return 0;
        if (n == "ALooper_pollOnce") {
            for (auto& [fd, src] : sources)
                if (src.loop == thread().state.tls + 1024 && pipes.contains(fd) && !pipes[fd].empty()
                    && (src.events & 1)) {
                    if (src.callback) throw std::runtime_error("unexpected looper callback");
                    if (b) put<uint32_t>(b, uint32_t(fd));
                    if (c) put<uint32_t>(c, 1);
                    if (d) put(d, src.userdata);
                    return src.ident;
                }
            if (current == 1 && threads[0].wait == Thread::parked) {
                paused = true;
                yield  = true;
            }
            return Addr(-3);
        }
        if (n == "ANativeWindow_fromSurface") return window;
        if (n == "ANativeWindow_acquire" || n == "ANativeWindow_release" || n == "ANativeWindow_setBuffersGeometry")
            return 0;
        if (n == "ASensorManager_getInstance") {
            if (!sensor) sensor = alloc(8);
            return sensor;
        }
        if (n == "ASensorManager_getDefaultSensor" || n == "ASensorManager_getSensorList") return 0;
        if (n == "ASensorManager_createEventQueue") return alloc(8);
        if (n == "AAssetManager_open" || n == "AAssetManager_openDir") {
            if (a != assets) return 0;
            string key = "assets" + normalize(text(b));
            if (n.ends_with("Dir")) {
                auto ref = alloc(8);
                for (auto& child : source.list(key + "/"))
                    if (child.find('/') == string::npos) dirs[ref].first.push_back(child);
                dirs.try_emplace(ref);
                return ref;
            }
            ++assetCount;
            if (!source.contains(key)) return 0;
            auto f       = std::make_shared<File>();
            f->data      = source.read(key, 128 << 20);
            auto ref     = alloc(8);
            streams[ref] = {f};
            return ref;
        }
        if (n == "AAssetDir_close") {
            dirs.erase(a);
            return 0;
        }
        if (n == "AAssetDir_rewind") {
            dirs.at(a).second = 0;
            return 0;
        }
        if (n == "AAssetDir_getNextFileName") {
            auto& [items, i] = dirs.at(a);
            return i == items.size() ? 0 : cstring(items[i++]);
        }
        if (n == "AAsset_getLength" || n == "AAsset_getLength64") return streams.at(a).file->data.size();
        if (n == "AAsset_close") {
            streams.erase(a);
            return 0;
        }
        if (n == "AAsset_read") return ioCall("read");
        if (n == "AAsset_seek" || n == "AAsset_seek64") return ioCall("lseek");
        throw std::runtime_error("missing Android adapter");
    }

    Addr Host::ioCall(const string& n) {
        const auto& x = state().x;
        Addr        a = x[0], b = x[1], c = x[2], d = x[3];
        if (n == "epoll_create" || n == "epoll_create1") {
            auto fd     = Addr(nextFd++);
            watches[fd] = {};
            return fd;
        }
        if (n == "epoll_ctl") {
            if (b == 2) watches.at(a).erase(c);
            else if (b == 1 || b == 3) watches.at(a)[c] = {get<uint32_t>(d), get<Addr>(d + 8)};
            else return error(22);
            return 0;
        }
        if (n == "poll" || n == "epoll_wait") {
            if (n == "poll") {
                if (b > 128) return error(22);
                d = c;
                c = b;
                b = a;
                a = 0;
            } else if (!watches.contains(a) || !c) return error(9);
            auto result = epoll(a, b, c);
            if (result || !uint32_t(d)) return result;
            thread().wait = Thread::io;
            thread().poll = {a, b, c};
            if (int32_t(d) > 0) thread().deadline = gameTime.read() + uint32_t(d) * 1000000ull;
            return 0;
        }
        if (n == "write" && pipes.contains(a - 1)) {
            auto& buf = pipes.at(a - 1);
            if (c > 65536 - buf.size()) return error(11);
            auto pos = buf.size();
            buf.resize(pos + c);
            read(b, buf.data() + pos, c);
            for (auto& t : threads)
                if (t.wait == Thread::io) {
                    auto [fd, p, max] = t.poll;
                    if (auto result = epoll(fd, p, max)) {
                        t.state.x[0] = result;
                        t.deadline   = 0;
                        t.wait       = Thread::ready;
                    }
                }
            return c;
        }
        if (n == "__read_chk" && c > d) throw std::runtime_error("read bound");
        if ((n == "read" || n == "__read_chk") && pipes.contains(a)) {
            auto& buf = pipes.at(a);
            if (buf.empty() && c) return error(11);
            size_t k = std::min(c, buf.size());
            write(b, buf.data(), k);
            buf.erase(buf.begin(), buf.begin() + k);
            return k;
        }
        if (n == "rename") {
            auto from = normalize(text(a)), to = normalize(text(b));
            if (!storage->find(from)) return error(2);
            return storage->rename(from, to) ? 0 : error(13);
        }
        if (n == "statvfs") {
            auto path = normalize(text(a));
            if (!storage->find(path)) return error(2);
            auto                 space = storage->available(path);
            std::array<Addr, 14> info{1, 1, 512ull << 20, space, space, 0, 0, 0, 1, 0, 255};
            write(b, info.data(), sizeof info);
            return 0;
        }
        if (n == "rewinddir") {
            dirs.at(a).second = 0;
            return 0;
        }
        if (n == "rmdir" || n == "remove" || n == "opendir" || n == "mkdir" || n == "stat" || n == "unlink"
            || n == "access" || n == "fopen" || n == "open" || n == "__open_2") {
            auto path = normalize(text(a));
            auto f    = storage->find(path);
            if (n == "opendir") {
                if (!f || !f->directory) return error(2, 0);
                Addr ref  = alloc(280);
                dirs[ref] = {storage->list(path), 0};
                return ref;
            }
            if (n == "mkdir") return f ? error(17) : storage->create(path, true) ? 0 : error(2);
            if (n == "rmdir" && (!f || !f->directory)) return error(f ? 20 : 2);
            if (n == "unlink" && f && f->directory) return error(21);
            if (n == "rmdir" || n == "unlink" || n == "remove") return storage->remove(path) ? 0 : error(2);
            if (n == "access") return f ? 0 : error(2);
            if (n == "stat") {
                if (!f) return error(2);
                std::array<Addr, 16> st{1, f->inode, f->directory ? 0x1000041edull : 0x1000081a4ull};
                st[6] = f->directory ? 4096 : f->asset.empty() ? f->data.size() : source.size(f->asset);
                st[7] = 4096;
                st[8] = (st[6] + 511) / 512;
                st[9] = st[11] = st[13] = (gameTime.read() + epoch) / 1000000000;
                write(b, st.data(), 128);
                return 0;
            }
            bool   stdio    = n == "fopen";
            string mode     = stdio ? text(b) : "";
            bool   append   = stdio ? mode.starts_with("a") : b & 1024;
            bool   truncate = stdio ? mode.starts_with("w") : b & 512;
            bool   create   = stdio ? append || truncate : b & 64;
            if (!f && create) f = storage->create(path, false);
            if (!f || f->directory) return error(2, stdio ? 0 : UINT64_MAX);
            if (truncate) {
                f->data.clear();
                f->asset.clear();
            }
            if (!f->asset.empty() && f->data.empty()) f->data = source.read(f->asset, 128 << 20);
            auto ref     = stdio ? alloc(160) : nextFd++;
            streams[ref] = {f, 0, append};
            return ref;
        }
        if (n == "closedir") {
            dirs.erase(a);
            return 0;
        }
        if (n == "readdir") {
            auto& [items, i] = dirs.at(a);
            if (i == items.size()) return 0;
            auto& name = items[i++];
            if (name.size() > 255) return error(36, 0);
            std::array<uint8_t, 280> buf{};
            buf[0]  = 1;
            buf[16] = 24;
            buf[17] = 1;
            buf[18] = 8;
            std::memcpy(buf.data() + 19, name.data(), name.size());
            write(a, buf.data(), buf.size());
            return a;
        }
        if (n == "close" && watches.erase(a)) return 0;
        if (n == "readlink") return error(storage->find(normalize(text(a))) ? 22 : 2);
        if (n == "write" && (a == 1 || a == 2)) return c;
        if (n == "read" && !a) return 0;
        bool stdio = n == "fwrite" || n == "fread";
        if (n == "fflush" && !a) {
            for (auto& [id, s] : streams) s.file->flush();
            return 0;
        }
        Addr       ref    = stdio ? d : n == "ungetc" || n == "fputc" || n == "fputs" ? b : n == "fgets" ? c : a;
        const auto offset = ref - dataSymbols.at("__sF");
        if (offset <= 304 && offset % 152 == 0) {
            if (n == "fileno") return offset / 152;
            if (n == "fflush" || n == "ferror" || n == "clearerr" || n == "fputs") return 0;
            if (n == "fwrite") return b ? c : 0;
            if (n == "fputc") return uint8_t(a);
            if (n == "feof") return offset == 0;
            if (n == "fread" || n == "fgets") return 0;
            if (n == "getc") return UINT64_MAX;
        }
        if (!streams.contains(ref)) {
            if (n == "read" || n == "__read_chk" || n == "write" || n == "close" || n == "fileno" || n == "fstat"
                || n == "lseek" || n == "fsync")
                return error(9);
            throw std::runtime_error("missing guest import");
        }
        auto& stream = streams.at(ref);
        auto& data   = stream.file->data;
        auto& pos    = stream.offset;
        if (n == "fclose" || n == "close") {
            stream.file->flush();
            streams.erase(ref);
            return 0;
        }
        if (n == "fflush" || n == "fsync") {
            stream.file->flush();
            return 0;
        }
        if (n == "rewind") {
            pos        = 0;
            stream.eof = false;
            stream.pushed.reset();
            return 0;
        }
        if (n == "ftruncate") {
            if (b > 128 << 20) return error(27);
            stream.file->asset.clear();
            data.resize(b);
            return 0;
        }
        if (n == "fgets") {
            if (!b || b > 1 << 20 || pos >= data.size()) return 0;
            auto lineEnd = pos;
            while (lineEnd < data.size() && lineEnd - pos < b - 1)
                if (data[lineEnd++] == '\n') break;
            write(a, data.data() + pos, lineEnd - pos);
            put<uint8_t>(a + lineEnd - pos, 0);
            pos = lineEnd;
            return a;
        }
        if (n == "fputs" || n == "fputc") {
            auto str = n == "fputs" ? text(a) : string(1, char(a));
            if (stream.append) pos = data.size();
            if (pos > (128ull << 20) - str.size()) return error(28);
            stream.file->asset.clear();
            if (pos + str.size() > data.size()) data.resize(pos + str.size());
            std::copy(str.begin(), str.end(), data.begin() + pos);
            pos += str.size();
            return n == "fputs" ? 0 : uint8_t(a);
        }
        if (n == "ftell" || n == "ftello") return pos;
        if (n == "feof") return stream.eof;
        if (n == "fileno") return a;
        if (n == "fstat") {
            std::array<Addr, 16> st{1, stream.file->inode, 0x1000081a4ull};
            st[6] = data.size();
            st[7] = 4096;
            st[8] = (data.size() + 511) / 512;
            write(b, st.data(), 128);
            return 0;
        }
        if (n == "clearerr") {
            stream.eof = false;
            return 0;
        }
        if (n == "getc") {
            if (pos >= data.size()) {
                stream.eof = true;
                return UINT64_MAX;
            }
            auto v = stream.pushed.value_or(data[pos++]);
            stream.pushed.reset();
            return v;
        }
        if (n == "ungetc") {
            if (!pos || stream.pushed || uint32_t(a) == UINT32_MAX) return UINT64_MAX;
            --pos;
            stream.pushed = uint8_t(a);
            stream.eof    = false;
            return uint8_t(a);
        }
        if (n == "ferror") return 0;
        if (n == "lseek" || n == "fseek" || n == "fseeko") {
            Addr base = c == 0 ? 0 : c == 1 ? pos : data.size();
            if (c > 2 || base + b > INT64_MAX) return error(22);
            pos        = base + b;
            stream.eof = false;
            stream.pushed.reset();
            return n == "lseek" ? pos : 0;
        }
        if (stdio && !b) return 0;
        if (c > (128ull << 20) / (stdio ? b : 1)) return error(22, stdio ? 0 : UINT64_MAX);
        Addr size = stdio ? b * c : c, ptr = stdio ? a : b;
        if (n == "read" || n == "__read_chk" || n == "fread") {
            auto amount = pos >= data.size() ? 0 : std::min<Addr>(size, data.size() - pos);
            if (amount) write(ptr, data.data() + pos, amount);
            if (amount && stream.pushed) {
                put(ptr, *stream.pushed);
                stream.pushed.reset();
            }
            pos        += amount;
            stream.eof  = amount < size;
            return stdio ? amount / b : amount;
        }
        if (n == "write" || n == "fwrite") {
            if (stream.append) pos = data.size();
            if (pos > (128ull << 20) - size) return error(28, stdio ? 0 : UINT64_MAX);
            stream.file->asset.clear();
            if (pos + size > data.size()) data.resize(pos + size);
            if (size) read(ptr, data.data() + pos, size);
            pos += size;
            return stdio ? c : size;
        }
        throw std::runtime_error("unsupported guest stream operation");
    }
} // namespace apk

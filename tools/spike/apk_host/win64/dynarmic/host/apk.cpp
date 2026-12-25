#include "apk.hpp"
#include <algorithm>

extern "C" int      nl_inflate(unsigned char*, unsigned, unsigned char*, unsigned);
extern "C" unsigned nl_crc(const unsigned char*, unsigned);

namespace apk {
    Bytes Archive::range(uint64_t pos, size_t size) {
        if (pos > length || size > length - pos) throw std::runtime_error("invalid ZIP offset");
        Bytes out(size);
        if (size && !file.seekg(pos).read(reinterpret_cast<char*>(out.data()), size))
            throw std::runtime_error("cannot read APK");
        return out;
    }

    Archive::Archive(const std::filesystem::path& path) : file(path, std::ios::binary | std::ios::ate) {
        const auto end = file.tellg();
        if (end < 22) throw std::runtime_error("not a readable APK");
        length    = static_cast<uint64_t>(end);
        auto tail = range(length - std::min<uint64_t>(length, 65557), std::min<uint64_t>(length, 65557));
        auto at   = tail.size() - 22;
        while (field<uint32_t>(tail, at) != 0x06054b50 || field<uint16_t>(tail, at + 20) != tail.size() - at - 22) {
            if (!at) throw std::runtime_error("missing ZIP directory");
            --at;
        }
        auto count = field<uint16_t>(tail, at + 10);
        auto size  = field<uint32_t>(tail, at + 12);
        auto pos   = field<uint32_t>(tail, at + 16);
        if (field<uint32_t>(tail, at + 4) || count != field<uint16_t>(tail, at + 8) || count == 0xffff
            || size > (64 << 20) || pos == UINT32_MAX)
            throw std::runtime_error("unsupported split or ZIP64 APK");
        auto directory = range(pos, size);
        entries.reserve(count);
        size_t cursor = 0;
        for (unsigned i = 0; i < count; ++i) {
            View head = slice(directory, cursor, 46);
            if (field<uint32_t>(head, 0) != 0x02014b50 || (field<uint16_t>(head, 8) & 1))
                throw std::runtime_error("invalid or encrypted ZIP entry");
            auto   name = slice(directory, cursor + 46, field<uint16_t>(head, 28));
            string key(reinterpret_cast<const char*>(name.data()), name.size());
            Entry  entry{
                field<uint32_t>(head, 24),
                field<uint32_t>(head, 20),
                field<uint32_t>(head, 42),
                field<uint32_t>(head, 16),
                field<uint16_t>(head, 10)
            };
            if (!entries.emplace(key, entry).second) throw std::runtime_error("duplicate ZIP entry");
            cursor += 46 + name.size() + field<uint16_t>(head, 30) + field<uint16_t>(head, 32);
            if (cursor > directory.size()) throw std::runtime_error("truncated ZIP directory");
        }
        paths.reserve(entries.size());
        for (const auto& [name, entry] : entries)
            if (!name.ends_with('/')) paths.push_back(name);
        std::sort(paths.begin(), paths.end());
    }

    Bytes Archive::read(const string& key, size_t limit) {
        auto found = entries.find(key);
        if (found == entries.end()) throw std::runtime_error("missing APK entry: " + key);
        const auto& e = found->second;
        if (e.size > limit || e.packed > imageLimit) throw std::runtime_error("oversized APK entry");
        auto& cached = cache[e.offset % cache.size()];
        if (cached.entry == &e) return cached.bytes;
        auto hdr = range(e.offset, 30);
        if (field<uint32_t>(hdr, 0) != 0x04034b50 || field<uint16_t>(hdr, 8) != e.method)
            throw std::runtime_error("invalid local ZIP header");
        auto raw = range(uint64_t(e.offset) + 30 + field<uint16_t>(hdr, 26) + field<uint16_t>(hdr, 28), e.packed);
        if (e.method == 8) {
            Bytes inflated(e.size);
            if (!nl_inflate(raw.data(), e.packed, inflated.data(), e.size))
                throw std::runtime_error("APK inflate failed: " + key);
            raw.swap(inflated);
        } else if (e.method || e.size != e.packed) throw std::runtime_error("unsupported ZIP compression");
        if (nl_crc(raw.data(), e.size) != e.crc) throw std::runtime_error("APK CRC mismatch: " + key);
        // Verify before caching. Callers receive a copy, not a mutable shared stream.
        if (e.size <= 64 * 1024 && key.starts_with("assets/")) {
            cached.bytes = Bytes(raw);
            cached.entry = &e;
        }
        return raw;
    }
    std::vector<string> Archive::list(string_view prefix) const {
        std::vector<string> names;
        for (auto it = std::lower_bound(paths.begin(), paths.end(), prefix);
             it != paths.end() && it->starts_with(prefix);
             ++it)
            names.emplace_back(it->substr(prefix.size()));
        return names;
    }
} // namespace apk

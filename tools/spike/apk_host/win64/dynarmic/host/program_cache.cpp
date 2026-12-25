#include "program_cache.hpp"
#include <algorithm>
#include <windows.h>

extern "C" unsigned nl_crc(const unsigned char*, unsigned);

namespace apk {
    namespace {
        constexpr uint32_t magic = 0x31434c4e; // NLC1
        struct Header {
            uint32_t version, count, crc;
        };
        struct Record {
            uint32_t key, value;
        };
        bool valid(size_t k, size_t n) { return k && k <= ProgramCache::maxKey && n && n <= ProgramCache::maxValue; }
    } // namespace
    size_t ProgramCache::get(string_view key, void* out, size_t available) {
        auto it = entries.find(key);
        if (it == entries.end()) {
            ++misses;
            return 0;
        }
        auto& blob = it->second;
        if (out && available >= blob.data.size()) {
            std::memcpy(out, blob.data.data(), blob.data.size());
            blob.stamp = ++clock;
            ++hits;
        }
        return blob.data.size();
    }
    void ProgramCache::put(string_view key, View data) {
        if (!valid(key.size(), data.size())) return;
        Blob  blob{Bytes(data.begin(), data.end()), ++clock};
        auto& slot  = entries[string(key)];
        bytes      -= slot.data.size();
        if (slot.data.empty()) bytes += key.size();
        slot   = std::move(blob);
        bytes += data.size();
        while (bytes > maxBytes || entries.size() > maxEntries) {
            auto victim  = std::min_element(entries.begin(), entries.end(), [](auto& a, auto& b) {
                return a.second.stamp < b.second.stamp;
            });
            bytes       -= victim->first.size() + victim->second.data.size();
            entries.erase(victim);
        }
        dirty = true;
        ++writes;
    }
    bool ProgramCache::load(const std::filesystem::path& path) noexcept {
        try {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            auto          length = in.tellg();
            if (length < std::streamoff(sizeof(Header))
                || length > std::streamoff(sizeof(Header) + maxEntries * sizeof(Record) + maxBytes))
                return false;
            Header h{};
            in.seekg(0);
            if (!in.read(reinterpret_cast<char*>(&h), sizeof(h)) || h.version != magic || h.count > maxEntries)
                return false;
            Bytes buf(size_t(length) - sizeof(h));
            if (!in.read(reinterpret_cast<char*>(buf.data()), buf.size())
                || nl_crc(buf.data(), unsigned(buf.size())) != h.crc)
                return false;
            ProgramCache loaded;
            View         remaining = buf;
            for (unsigned i = 0; i < h.count; ++i) {
                const auto r = field<Record>(remaining, 0);
                remaining    = remaining.subspan(sizeof(r));
                if (!valid(r.key, r.value) || r.key + r.value > remaining.size()
                    || loaded.bytes + r.key + r.value > maxBytes)
                    return false;
                loaded.put(
                    string_view(reinterpret_cast<const char*>(remaining.data()), r.key),
                    remaining.subspan(r.key, r.value)
                );
                remaining = remaining.subspan(r.key + r.value);
            }
            if (!remaining.empty() || loaded.entries.size() != h.count) return false;
            loaded.writes = 0;
            loaded.dirty  = false;
            *this         = std::move(loaded);
            return true;
        } catch (...) {
            return false;
        }
    }
    bool ProgramCache::save(const std::filesystem::path& path) const noexcept {
        if (!dirty) return true;
        try {
            Bytes file(sizeof(Header) + entries.size() * sizeof(Record) + bytes);
            auto  pos    = file.data() + sizeof(Header);
            auto  append = [&](const void* p, size_t n) {
                std::memcpy(pos, p, n);
                pos += n;
            };
            for (auto& [key, value] : entries) {
                Record r{uint32_t(key.size()), uint32_t(value.data.size())};
                append(&r, sizeof(r));
                append(key.data(), key.size());
                append(value.data.data(), value.data.size());
            }
            Header h{
                magic,
                uint32_t(entries.size()),
                nl_crc(file.data() + sizeof(Header), unsigned(file.size() - sizeof(Header)))
            };
            std::memcpy(file.data(), &h, sizeof(h));
            auto temp = path;
            temp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".new";
            HANDLE out =
                CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (out == INVALID_HANDLE_VALUE) return false;
            DWORD written{};
            bool  ok = WriteFile(out, file.data(), DWORD(file.size()), &written, nullptr) && written == file.size();
            if (!CloseHandle(out)) ok = false;
            if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
            DeleteFileW(temp.c_str());
        } catch (...) {}
        return false;
    }
} // namespace apk

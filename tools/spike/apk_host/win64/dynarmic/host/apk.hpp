#pragma once
#include <cstdint>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace apk {
    using Bytes = std::vector<uint8_t>;
    using View  = std::span<const uint8_t>;
    using Addr  = uint64_t;
    using std::string;
    using std::string_view;
    constexpr size_t imageLimit = 512ull << 20;

    // ZIP names are never turned into paths on the Windows filesystem.
    struct Source {
        virtual ~Source()                                                 = default;
        virtual bool                contains(const string& key) const     = 0;
        virtual size_t              size(const string& key) const         = 0;
        virtual Bytes               read(const string& key, size_t limit) = 0;
        virtual std::vector<string> list(string_view prefix) const        = 0;
    };

    class Archive final : public Source {
        struct Entry {
            uint32_t size, packed, offset, crc;
            uint16_t method;
        };
        std::ifstream file;
        uint64_t      length;
        // Keys and entries are immutable once the central directory is parsed.
        std::unordered_map<string, Entry> entries;
        std::vector<string_view>          paths;
        // Direct-mapped and bounded: at most 257 small assets, never entire DSOs.
        struct Cached {
            const Entry* entry{};
            Bytes        bytes;
        };
        std::array<Cached, 257> cache{};
        Bytes                   range(uint64_t pos, size_t size);

    public:
        explicit Archive(const std::filesystem::path&);
        bool                contains(const string& key) const override { return entries.contains(key); }
        size_t              size(const string& key) const override { return entries.at(key).size; }
        Bytes               read(const string& key, size_t limit) override;
        std::vector<string> list(string_view prefix) const override;
    };
    inline View slice(View bytes, uint64_t start, uint64_t length) {
        if (start > bytes.size() || length > bytes.size() - start) throw std::runtime_error("truncated APK or ELF");
        return bytes.subspan(start, length);
    }
    template <class T>
    T field(View bytes, uint64_t addr) {
        T    out;
        auto data = slice(bytes, addr, sizeof(T));
        std::memcpy(&out, data.data(), sizeof(T));
        return out;
    }
} // namespace apk

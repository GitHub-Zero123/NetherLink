#pragma once
#include "apk.hpp"
#include <map>

namespace apk {
    // Keys are opaque binary strings produced by the EGL implementation.
    // The display owner serializes callbacks; no file I/O occurs during a draw.
    class ProgramCache {
        struct Blob {
            Bytes    data;
            uint64_t stamp;
        };
        std::map<string, Blob, std::less<>> entries;
        size_t                              bytes{};
        uint64_t                            clock{};
        bool                                dirty{};

    public:
        static constexpr size_t maxBytes = 64u << 20, maxEntries = 4096, maxKey = 1024, maxValue = 8u << 20;
        size_t                  hits{}, misses{}, writes{};
        size_t                  get(string_view key, void* out, size_t available);
        void                    put(string_view key, View data);
        bool                    load(const std::filesystem::path& path) noexcept;
        bool                    save(const std::filesystem::path& path) const noexcept;
    };
} // namespace apk

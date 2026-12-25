#pragma once
#include "apk.hpp"

namespace apk {
    // No Android sound output backend is installed. A footstep or a block
    // interaction otherwise schedules work through an uninitialized callback.
    // Present an empty sound catalog to the game, without modifying the APK,
    // signed metadata, or the rest of each resource pack.
    class SilentPacks final : public Source {
        Source& archive;
        bool    catalog(const string& key) const {
            return key.starts_with("assets/assets/resource_packs/") && key.ends_with("/sounds/sound_definitions.json")
                && archive.contains(key);
        }

    public:
        explicit SilentPacks(Source& base) : archive(base) {}
        bool   contains(const string& key) const override { return archive.contains(key); }
        size_t size(const string& key) const override { return catalog(key) ? 2 : archive.size(key); }
        Bytes  read(const string& key, size_t limit) override {
            if (!catalog(key)) return archive.read(key, limit);
            if (limit < 2) throw std::runtime_error("sound catalog exceeds asset limit");
            return {'{', '}'};
        }
        std::vector<string> list(string_view prefix) const override { return archive.list(prefix); }
    };
} // namespace apk

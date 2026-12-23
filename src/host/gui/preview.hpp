#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

namespace nl::gui {
    struct Preview {
        int                       width = 0, height = 0;
        std::vector<std::uint8_t> rgba;
    };
    Preview decodePreview(const std::filesystem::path& path);
} // namespace nl::gui

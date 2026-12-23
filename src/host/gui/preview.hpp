#pragma once
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

namespace nl::gui {
    struct Preview {
        int                       width = 0, height = 0;
        std::vector<std::uint8_t> rgba;
    };
    Preview decodePreview(const std::filesystem::path& path);
    Preview decodeIcons(std::string_view png);
} // namespace nl::gui

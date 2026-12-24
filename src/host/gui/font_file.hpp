#pragma once
#include <filesystem>

namespace nl::gui {

    // Registers a system font from a read-only mapping of the file. Its pages are shared with
    // the OS cache instead of being copied into the process: CJK fonts are tens of megabytes.
    // A file is mapped once however many faces come from it, and stays mapped until exit
    // because RmlUi keeps pointing into it.
    bool loadSystemFont(const std::filesystem::path& file, const char* family, bool bold, bool fallback, int face);

} // namespace nl::gui

#include "font_file.hpp"
#include <RmlUi/Core.h>
#include <map>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nl::gui {
    namespace {
        struct Mapping {
            const Rml::byte* data = nullptr;
            std::size_t      size = 0;
        };
        // Never unmapped: the process ends right after the font engine shuts down.
        Mapping map(const std::filesystem::path& file) {
            Mapping result;
#ifdef _WIN32
            const HANDLE handle = CreateFileW(
                file.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr
            );
            if (handle == INVALID_HANDLE_VALUE) return result;
            LARGE_INTEGER size{};
            if (GetFileSizeEx(handle, &size) && size.QuadPart > 0) {
                if (const HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
                    if (const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0))
                        result = {static_cast<const Rml::byte*>(view), static_cast<std::size_t>(size.QuadPart)};
                    CloseHandle(mapping); // the view keeps the mapping alive
                }
            }
            CloseHandle(handle);
#else
            const int descriptor = open(file.c_str(), O_RDONLY | O_CLOEXEC);
            if (descriptor < 0) return result;
            struct stat status{};
            if (fstat(descriptor, &status) == 0 && status.st_size > 0) {
                const auto size = static_cast<std::size_t>(status.st_size);
                void*      view = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, descriptor, 0);
                if (view != MAP_FAILED) result = {static_cast<const Rml::byte*>(view), size};
            }
            close(descriptor);
#endif
            return result;
        }
    } // namespace

    bool loadSystemFont(const std::filesystem::path& file, const char* family, bool bold, bool fallback, int face) {
        static std::map<std::filesystem::path, Mapping> mapped;
        auto [entry, added] = mapped.try_emplace(file);
        if (added) entry->second = map(file);
        if (!entry->second.data) return false;
        return Rml::LoadFontFace(
            Rml::Span<const Rml::byte>(entry->second.data, entry->second.size),
            family,
            Rml::Style::FontStyle::Normal,
            bold ? Rml::Style::FontWeight::Bold : Rml::Style::FontWeight::Normal,
            fallback,
            face
        );
    }
} // namespace nl::gui

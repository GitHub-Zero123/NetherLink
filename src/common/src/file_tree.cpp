#include "netherlink/common/file_tree.hpp"

#include "netherlink/common/bytes.hpp"

#include <algorithm>
#include <fstream>
#include <system_error>

namespace nl {

namespace fs = std::filesystem;

fs::path pathFromUtf8(const std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

bool isSafeRelativePath(const std::string_view path) noexcept {
    if (path.empty() || path.size() > 1024) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end     = std::min(path.find('/', start), path.size());
        const auto segment = path.substr(start, end - start);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        for (const char c : segment) {
            if (c == '\\' || c == ':' || static_cast<unsigned char>(c) < 0x20) {
                return false;
            }
        }
        start = end + 1;
    }
    return isValidUtf8(path);
}

bool isSafeName(const std::string_view name) noexcept {
    return name.find('/') == std::string_view::npos && isSafeRelativePath(name);
}

fs::path joinRelative(const fs::path& root, const std::string_view path) {
    return root / pathFromUtf8(path);
}

Result<FileEntry> hashFile(const fs::path& file, std::string relativePath) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return makeError(ErrorCode::internal_error, "Cannot read " + pathToUtf8(file));
    }
    FileEntry     entry;
    ContentHasher hasher;
    std::uint8_t  buffer[64 * 1024];
    while (in) {
        in.read(reinterpret_cast<char*>(buffer), sizeof(buffer));
        const auto count = static_cast<std::size_t>(in.gcount());
        hasher.update({buffer, count});
        entry.size += count;
    }
    if (in.bad()) {
        return makeError(ErrorCode::internal_error, "Cannot read " + pathToUtf8(file));
    }
    entry.path = std::move(relativePath);
    entry.hash = hasher.hex();
    return entry;
}

Result<std::vector<FileEntry>> scanFileTree(const fs::path& root, const FileFilter& skip) {
    std::vector<FileEntry> files;
    std::error_code        error;
    if (!fs::is_directory(root, error)) {
        return files;
    }
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error);
    const fs::recursive_directory_iterator end;
    for (; !error && it != end; it.increment(error)) {
        const auto relative  = pathToUtf8(it->path().lexically_relative(root));
        const auto name      = pathToUtf8(it->path().filename());
        const bool directory = it->is_directory(error);
        if (skip && skip(relative, name, directory)) {
            if (directory) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (directory || !it->is_regular_file(error)) {
            continue;
        }
        if (!isSafeRelativePath(relative)) {
            return makeError(ErrorCode::invalid_argument, "Unsupported file name: " + pathToUtf8(it->path()));
        }
        auto entry = hashFile(it->path(), relative);
        if (!entry) {
            return std::move(entry).error();
        }
        files.push_back(std::move(entry).value());
    }
    if (error) {
        return makeError(ErrorCode::internal_error, "Cannot list " + pathToUtf8(root) + ": " + error.message());
    }
    std::sort(files.begin(), files.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    return files;
}

} // namespace nl

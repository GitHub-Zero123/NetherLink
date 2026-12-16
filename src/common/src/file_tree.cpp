#include "netherlink/common/file_tree.hpp"

#include "netherlink/common/bytes.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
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

std::int64_t fileMtime(const fs::path& file) {
    std::error_code error;
    const auto      time = fs::last_write_time(file, error);
    return error ? 0 : static_cast<std::int64_t>(time.time_since_epoch().count());
}

std::optional<std::string> HashCache::find(const fs::path& file, const std::uint64_t size, const std::int64_t mtime) {
    const auto found = entries_.find(pathToUtf8(file));
    if (found == entries_.end() || found->second.size != size || found->second.mtime != mtime || mtime == 0) {
        ++misses_;
        return std::nullopt;
    }
    ++hits_;
    return found->second.hash;
}

void HashCache::put(const fs::path& file, const std::uint64_t size, const std::int64_t mtime, std::string hash) {
    entries_[pathToUtf8(file)] = Entry{size, mtime, std::move(hash)};
}

void HashCache::erase(const fs::path& file) {
    entries_.erase(pathToUtf8(file));
}

void HashCache::pruneUnder(const fs::path& root, const std::set<std::string>& keep) {
    auto prefix = pathToUtf8(root);
    if (!prefix.ends_with('/')) {
        prefix += '/';
    }
    for (auto it = entries_.lower_bound(prefix); it != entries_.end() && it->first.starts_with(prefix);) {
        it = keep.contains(it->first) ? std::next(it) : entries_.erase(it);
    }
}

void HashCache::load(const fs::path& cacheFile) {
    entries_.clear();
    std::ifstream in(cacheFile, std::ios::binary);
    std::string   line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        Entry              entry;
        std::string        path;
        if (fields >> entry.hash >> entry.size >> entry.mtime && fields.get() == ' ' && std::getline(fields, path) && !path.empty()) {
            entries_[path] = std::move(entry);
        }
    }
}

bool HashCache::save(const fs::path& cacheFile) const {
    std::error_code error;
    fs::create_directories(cacheFile.parent_path(), error);
    auto temp = cacheFile;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        for (const auto& [path, entry] : entries_) {
            out << entry.hash << ' ' << entry.size << ' ' << entry.mtime << ' ' << path << '\n';
        }
        if (!out) {
            return false;
        }
    }
    fs::rename(temp, cacheFile, error);
    return !error;
}

Result<std::vector<FileEntry>> scanFileTree(const fs::path& root, const FileFilter& skip, HashCache* cache) {
    std::vector<FileEntry> files;
    std::error_code        error;
    if (!fs::is_directory(root, error)) {
        if (cache) {
            cache->pruneUnder(root); // 整个目录都没了
        }
        return files;
    }
    std::set<std::string> visited; // 这次扫到的文件：缓存里 root 下的其他条目都已失效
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
        if (cache) {
            const auto size  = it->file_size(error);
            const auto mtime = fileMtime(it->path());
            if (error) {
                break;
            }
            visited.insert(pathToUtf8(it->path()));
            if (auto hash = cache->find(it->path(), size, mtime)) {
                files.push_back(FileEntry{relative, size, std::move(*hash)});
                continue;
            }
            auto entry = hashFile(it->path(), relative);
            if (!entry) {
                return std::move(entry).error();
            }
            // 读的过程中文件又被改了：这次不缓存，下次重新读
            if (entry.value().size == size && fileMtime(it->path()) == mtime) {
                cache->put(it->path(), size, mtime, entry.value().hash);
            }
            files.push_back(std::move(entry).value());
            continue;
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
    if (cache) {
        cache->pruneUnder(root, visited);
    }
    std::sort(files.begin(), files.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    return files;
}

} // namespace nl

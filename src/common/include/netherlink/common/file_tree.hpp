#pragma once

#include "netherlink/common/error.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace nl {

// Mod 同步两端共用的文件清单（design.md §10）。路径一律是包内的相对路径，用 '/' 分隔。
struct FileEntry {
    std::string   path;
    std::uint64_t size = 0;
    std::string   hash; // ContentHasher::hex()
};

// 包内相对路径：非空，'/' 分隔，没有空段、"."、".."，不含 '\\'、':' 和控制字符。
[[nodiscard]] bool isSafeRelativePath(std::string_view path) noexcept;
// 包名（目录名）：一段安全的相对路径。
[[nodiscard]] bool isSafeName(std::string_view name) noexcept;

// 本机路径与 UTF-8 文本互转（Windows 上 path(std::string) 会按 ANSI 代码页解释，不能直接用）。
[[nodiscard]] std::filesystem::path pathFromUtf8(std::string_view text);
[[nodiscard]] std::string           pathToUtf8(const std::filesystem::path& path); // '/' 分隔

// 相对路径（'/' 分隔）→ 本机路径；调用方先用 isSafeRelativePath 校验。
[[nodiscard]] std::filesystem::path joinRelative(const std::filesystem::path& root, std::string_view path);

// 计算一个文件的大小和指纹。
[[nodiscard]] Result<FileEntry> hashFile(const std::filesystem::path& file, std::string relativePath);

// 文件指纹缓存：按本机路径记下 (大小, 修改时间, 指纹)，大小和修改时间都没变时不再读取文件。
// 存成文本文件（每行 "指纹 大小 修改时间 路径"），只在本机使用，不跨设备。
class HashCache {
public:
    [[nodiscard]] std::optional<std::string> find(const std::filesystem::path& file, std::uint64_t size, std::int64_t mtime);
    void put(const std::filesystem::path& file, std::uint64_t size, std::int64_t mtime, std::string hash);
    void erase(const std::filesystem::path& file);
    // 删除 root 目录下、不在 keep 里的条目（keep 为 UTF-8 本机路径）；scanFileTree 扫完一棵树后调用，
    // 这样被删除的文件、目录不会留下过期条目。
    void pruneUnder(const std::filesystem::path& root, const std::set<std::string>& keep = {});
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    // 读取失败（不存在、格式不对）时从空缓存开始
    void load(const std::filesystem::path& cacheFile);
    [[nodiscard]] bool save(const std::filesystem::path& cacheFile) const;
    [[nodiscard]] std::size_t hits() const noexcept { return hits_; }
    [[nodiscard]] std::size_t misses() const noexcept { return misses_; }

private:
    struct Entry {
        std::uint64_t size  = 0;
        std::int64_t  mtime = 0;
        std::string   hash;
    };
    std::map<std::string, Entry> entries_; // 键：UTF-8 本机路径
    std::size_t                  hits_   = 0;
    std::size_t                  misses_ = 0;
};

// 文件的修改时间（本机时钟的计数，只用于和缓存比较）；失败返回 0。
[[nodiscard]] std::int64_t fileMtime(const std::filesystem::path& file);

// 递归列出 root 下的普通文件（按路径排序）；skip 返回 true 的条目（文件或目录，参数是相对路径和文件名）被跳过。
// root 不存在时返回空列表。
using FileFilter = std::function<bool(std::string_view relativePath, std::string_view name, bool directory)>;
// cache 非空时先查缓存，没命中再读文件，并把结果写回缓存；扫完后删掉 root 下已经不存在的文件的条目。
[[nodiscard]] Result<std::vector<FileEntry>> scanFileTree(
    const std::filesystem::path& root, const FileFilter& skip = {}, HashCache* cache = nullptr
);

} // namespace nl

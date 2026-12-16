#pragma once

#include "netherlink/common/error.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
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

// 递归列出 root 下的普通文件（按路径排序）；skip 返回 true 的条目（文件或目录，参数是相对路径和文件名）被跳过。
// root 不存在时返回空列表。
using FileFilter = std::function<bool(std::string_view relativePath, std::string_view name, bool directory)>;
[[nodiscard]] Result<std::vector<FileEntry>> scanFileTree(const std::filesystem::path& root, const FileFilter& skip = {});

} // namespace nl

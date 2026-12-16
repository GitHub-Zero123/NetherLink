#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nl {

using Bytes = std::vector<std::uint8_t>;

[[nodiscard]] inline std::span<const std::uint8_t> asBytes(const std::string_view text) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

[[nodiscard]] inline std::string_view asText(const std::span<const std::uint8_t> bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void appendU32BE(Bytes& out, std::uint32_t value);
[[nodiscard]] std::uint32_t readU32BE(std::span<const std::uint8_t> bytes) noexcept; // 至少 4 字节

[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept;
[[nodiscard]] std::string toHex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string toBase64(std::span<const std::uint8_t> bytes);
// 标准字母表、要求补齐；有非法字符或长度不对时返回空。
[[nodiscard]] std::optional<Bytes> fromBase64(std::string_view text);

// 文件内容指纹（FNV-1a 64），用于 Mod 同步时比对两端文件是否相同，不用于安全用途。
class ContentHasher {
public:
    void update(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] std::string hex() const; // 16 位小写十六进制

private:
    std::uint64_t state_ = 0xcbf29ce484222325ULL;
};

} // namespace nl

#pragma once

#include <cstdint>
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

} // namespace nl

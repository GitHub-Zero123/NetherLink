#include "netherlink/common/bytes.hpp"

namespace nl {

void appendU32BE(Bytes& out, const std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

std::uint32_t readU32BE(const std::span<const std::uint8_t> bytes) noexcept {
    return (static_cast<std::uint32_t>(bytes[0]) << 24U) | (static_cast<std::uint32_t>(bytes[1]) << 16U)
         | (static_cast<std::uint32_t>(bytes[2]) << 8U) | static_cast<std::uint32_t>(bytes[3]);
}

bool isValidUtf8(const std::string_view text) noexcept {
    std::size_t index = 0;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t   length    = 0;
        std::uint32_t codePoint = 0;
        if (lead < 0x80U) {
            ++index;
            continue;
        }
        if ((lead & 0xE0U) == 0xC0U) {
            length    = 2;
            codePoint = lead & 0x1FU;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length    = 3;
            codePoint = lead & 0x0FU;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length    = 4;
            codePoint = lead & 0x07U;
        } else {
            return false;
        }
        if (index + length > text.size()) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            codePoint = (codePoint << 6U) | (next & 0x3FU);
        }
        // 拒绝超长编码、代理区与超出 Unicode 范围的码点。
        const bool overlong = (length == 2 && codePoint < 0x80U) || (length == 3 && codePoint < 0x800U)
                           || (length == 4 && codePoint < 0x10000U);
        if (overlong || (codePoint >= 0xD800U && codePoint <= 0xDFFFU) || codePoint > 0x10FFFFU) {
            return false;
        }
        index += length;
    }
    return true;
}

std::string toHex(const std::span<const std::uint8_t> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string    out;
    out.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        out.push_back(digits[byte >> 4U]);
        out.push_back(digits[byte & 0x0FU]);
    }
    return out;
}

std::string toBase64(const std::span<const std::uint8_t> bytes) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string    out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    std::size_t index = 0;
    for (; index + 3 <= bytes.size(); index += 3) {
        const std::uint32_t chunk = (static_cast<std::uint32_t>(bytes[index]) << 16U)
                                  | (static_cast<std::uint32_t>(bytes[index + 1]) << 8U) | bytes[index + 2];
        out.push_back(alphabet[(chunk >> 18U) & 0x3FU]);
        out.push_back(alphabet[(chunk >> 12U) & 0x3FU]);
        out.push_back(alphabet[(chunk >> 6U) & 0x3FU]);
        out.push_back(alphabet[chunk & 0x3FU]);
    }
    const std::size_t remaining = bytes.size() - index;
    if (remaining == 1) {
        const std::uint32_t chunk = static_cast<std::uint32_t>(bytes[index]) << 16U;
        out.push_back(alphabet[(chunk >> 18U) & 0x3FU]);
        out.push_back(alphabet[(chunk >> 12U) & 0x3FU]);
        out += "==";
    } else if (remaining == 2) {
        const std::uint32_t chunk =
            (static_cast<std::uint32_t>(bytes[index]) << 16U) | (static_cast<std::uint32_t>(bytes[index + 1]) << 8U);
        out.push_back(alphabet[(chunk >> 18U) & 0x3FU]);
        out.push_back(alphabet[(chunk >> 12U) & 0x3FU]);
        out.push_back(alphabet[(chunk >> 6U) & 0x3FU]);
        out.push_back('=');
    }
    return out;
}

std::optional<Bytes> fromBase64(const std::string_view text) {
    if (text.size() % 4 != 0) {
        return std::nullopt;
    }
    const auto value = [](const char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    Bytes out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t index = 0; index < text.size(); index += 4) {
        const bool last    = index + 4 == text.size();
        const int  padding = last ? (text[index + 3] == '=' ? (text[index + 2] == '=' ? 2 : 1) : 0) : 0;
        std::uint32_t chunk = 0;
        for (int offset = 0; offset < 4; ++offset) {
            const char c = text[index + offset];
            int digit = 0;
            if (offset >= 4 - padding) {
                if (c != '=') return std::nullopt;
            } else if ((digit = value(c)) < 0) {
                return std::nullopt;
            }
            chunk = (chunk << 6U) | static_cast<std::uint32_t>(digit);
        }
        out.push_back(static_cast<std::uint8_t>(chunk >> 16U));
        if (padding < 2) out.push_back(static_cast<std::uint8_t>((chunk >> 8U) & 0xFFU));
        if (padding < 1) out.push_back(static_cast<std::uint8_t>(chunk & 0xFFU));
    }
    return out;
}

void ContentHasher::update(const std::span<const std::uint8_t> bytes) noexcept {
    for (const auto byte : bytes) {
        state_ = (state_ ^ byte) * 0x100000001b3ULL;
    }
}

std::string ContentHasher::hex() const {
    std::uint8_t bytes[8];
    for (int index = 0; index < 8; ++index) {
        bytes[index] = static_cast<std::uint8_t>(state_ >> (56 - index * 8));
    }
    return toHex(bytes);
}

} // namespace nl

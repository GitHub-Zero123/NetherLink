#pragma once

#include "netherlink/common/error.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace nl::ui {

// 自带的 QR 码编码器（ISO/IEC 18004，字节模式，版本 1–40），不依赖第三方库。
// 只用于在 PC 上显示配对二维码，因此只实现编码，不实现解码。
enum class QrEcc : std::uint8_t {
    low,      // 约 7% 纠错
    medium,   // 约 15%
    quartile, // 约 25%
    high,     // 约 30%
};

class QrCode {
public:
    // 以 UTF-8 字节编码文本，选择能容纳数据的最小版本；在不增大版本的前提下，boostEcc 会尽量提高纠错等级。
    static Result<QrCode> encodeText(std::string_view text, QrEcc minimumEcc = QrEcc::medium, bool boostEcc = true);

    [[nodiscard]] int   size() const noexcept { return size_; }
    [[nodiscard]] int   version() const noexcept { return version_; }
    [[nodiscard]] int   mask() const noexcept { return mask_; }
    [[nodiscard]] QrEcc ecc() const noexcept { return ecc_; }
    // 坐标越界时返回 false（浅色），方便绘制静区。
    [[nodiscard]] bool module(int x, int y) const noexcept;

private:
    QrCode(int version, QrEcc ecc, const std::vector<std::uint8_t>& dataCodewords);

    void setFunction(int x, int y, bool dark);
    void drawFunctionPatterns();
    void drawFinder(int x, int y);
    void drawAlignment(int x, int y);
    void drawFormatBits(int mask);
    void drawVersion();
    void drawCodewords(const std::vector<std::uint8_t>& codewords);
    void applyMask(int mask);
    [[nodiscard]] long penalty() const;

    int                            version_ = 1;
    int                            size_    = 21;
    QrEcc                          ecc_     = QrEcc::medium;
    int                            mask_    = 0;
    std::vector<std::vector<bool>> modules_;
    std::vector<std::vector<bool>> isFunction_;
};

namespace qr_detail {
// 以下供单元测试对照规范中的已知数据。
[[nodiscard]] std::vector<std::uint8_t> reedSolomonRemainder(const std::vector<std::uint8_t>& data, int degree);
[[nodiscard]] std::uint32_t             formatBits(QrEcc ecc, int mask);
[[nodiscard]] std::uint32_t             versionBits(int version);
[[nodiscard]] int                       dataCodewords(int version, QrEcc ecc);
[[nodiscard]] std::vector<int>          alignmentPositions(int version);
} // namespace qr_detail

} // namespace nl::ui

#include "netherlink/ui/qr_code.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>

namespace nl::ui {

namespace {

// 规范表 9：每块纠错码字数与块数，按 [纠错等级][版本] 索引（版本 0 不用）。
constexpr std::array<std::array<std::int8_t, 41>, 4> kEccCodewordsPerBlock{{
    {-1, 7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28, 28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30},
    {-1, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26, 26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28},
    {-1, 13, 22, 18, 26, 18, 24, 18, 22, 20, 24, 28, 26, 24, 20, 30, 24, 28, 28, 26, 30, 28, 30, 30, 30, 30, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30},
    {-1, 17, 28, 22, 16, 22, 28, 26, 26, 24, 28, 24, 28, 22, 24, 24, 30, 28, 28, 26, 28, 30, 24, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30},
}};

constexpr std::array<std::array<std::int8_t, 41>, 4> kErrorCorrectionBlocks{{
    {-1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9, 10, 12, 12, 12, 13, 14, 15, 16, 17, 18, 19, 19, 20, 21, 22, 24, 25},
    {-1, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16, 17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49},
    {-1, 1, 1, 2, 2, 4, 4, 6, 6, 8, 8, 8, 10, 12, 16, 12, 17, 16, 18, 21, 20, 23, 23, 25, 27, 29, 34, 34, 35, 38, 40, 43, 45, 48, 51, 53, 56, 59, 62, 65, 68},
    {-1, 1, 1, 2, 4, 4, 4, 5, 6, 8, 8, 11, 11, 16, 16, 18, 16, 19, 21, 25, 25, 25, 34, 30, 32, 35, 37, 40, 42, 45, 48, 51, 54, 57, 60, 63, 66, 70, 74, 77, 81},
}};

constexpr int kMinVersion = 1;
constexpr int kMaxVersion = 40;

int eccIndex(const QrEcc ecc) noexcept {
    return static_cast<int>(ecc);
}

// 格式信息中的纠错等级编码：L=01、M=00、Q=11、H=10。
std::uint32_t eccFormatBits(const QrEcc ecc) noexcept {
    switch (ecc) {
        case QrEcc::low: return 1;
        case QrEcc::medium: return 0;
        case QrEcc::quartile: return 3;
        case QrEcc::high: return 2;
    }
    return 0;
}

bool bitAt(const std::uint32_t value, const int index) noexcept {
    return ((value >> index) & 1U) != 0;
}

// 版本中除功能图形外、可放数据与纠错码字的模块数（含剩余位）。
int rawDataModules(const int version) noexcept {
    int result = (16 * version + 128) * version + 64;
    if (version >= 2) {
        const int alignments = version / 7 + 2;
        result -= (25 * alignments - 10) * alignments - 55;
        if (version >= 7) {
            result -= 36;
        }
    }
    return result;
}

// 字节模式的字符计数位数。
int byteCountBits(const int version) noexcept {
    return version <= 9 ? 8 : 16;
}

// GF(2^8)，本原多项式 x^8 + x^4 + x^3 + x^2 + 1（0x11D）。
std::uint8_t gfMultiply(const std::uint8_t x, const std::uint8_t y) noexcept {
    unsigned z = 0;
    for (int i = 7; i >= 0; --i) {
        z = (z << 1U) ^ ((z >> 7U) * 0x11DU);
        z ^= ((static_cast<unsigned>(y) >> i) & 1U) * x;
    }
    return static_cast<std::uint8_t>(z);
}

std::vector<std::uint8_t> reedSolomonDivisor(const int degree) {
    std::vector<std::uint8_t> result(static_cast<std::size_t>(degree), 0);
    result.back()     = 1;
    std::uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (std::size_t j = 0; j < result.size(); ++j) {
            result[j] = gfMultiply(result[j], root);
            if (j + 1 < result.size()) {
                result[j] ^= result[j + 1];
            }
        }
        root = gfMultiply(root, 0x02);
    }
    return result;
}

std::vector<std::uint8_t> remainderWith(const std::vector<std::uint8_t>& data, const std::vector<std::uint8_t>& divisor) {
    std::vector<std::uint8_t> result(divisor.size(), 0);
    for (const auto byte : data) {
        const auto factor = static_cast<std::uint8_t>(byte ^ result.front());
        result.erase(result.begin());
        result.push_back(0);
        for (std::size_t i = 0; i < result.size(); ++i) {
            result[i] ^= gfMultiply(divisor[i], factor);
        }
    }
    return result;
}

// 分块、计算纠错码字并交织（规范 7.6）。
std::vector<std::uint8_t> addEccAndInterleave(const std::vector<std::uint8_t>& data, const int version, const QrEcc ecc) {
    const int blocks          = kErrorCorrectionBlocks[eccIndex(ecc)][version];
    const int blockEccLength  = kEccCodewordsPerBlock[eccIndex(ecc)][version];
    const int rawCodewords    = rawDataModules(version) / 8;
    const int shortBlocks     = blocks - rawCodewords % blocks;
    const int shortBlockLength = rawCodewords / blocks;

    const auto                             divisor = reedSolomonDivisor(blockEccLength);
    std::vector<std::vector<std::uint8_t>> all;
    std::size_t                            offset = 0;
    for (int i = 0; i < blocks; ++i) {
        const auto length = static_cast<std::size_t>(shortBlockLength - blockEccLength + (i < shortBlocks ? 0 : 1));
        std::vector<std::uint8_t> block(data.begin() + static_cast<std::ptrdiff_t>(offset),
                                        data.begin() + static_cast<std::ptrdiff_t>(offset + length));
        offset += length;
        const auto eccBytes = remainderWith(block, divisor);
        if (i < shortBlocks) {
            block.push_back(0); // 占位，使所有块等长，交织时跳过
        }
        block.insert(block.end(), eccBytes.begin(), eccBytes.end());
        all.push_back(std::move(block));
    }

    std::vector<std::uint8_t> result;
    result.reserve(static_cast<std::size_t>(rawCodewords));
    for (std::size_t i = 0; i < all.front().size(); ++i) {
        for (std::size_t j = 0; j < all.size(); ++j) {
            if (i != static_cast<std::size_t>(shortBlockLength - blockEccLength) || static_cast<int>(j) >= shortBlocks) {
                result.push_back(all[j][i]);
            }
        }
    }
    return result;
}

class BitBuffer {
public:
    void append(const std::uint32_t value, const int length) {
        for (int i = length - 1; i >= 0; --i) {
            bits_.push_back(bitAt(value, i));
        }
    }
    [[nodiscard]] std::size_t size() const noexcept { return bits_.size(); }
    [[nodiscard]] std::vector<std::uint8_t> bytes() const {
        std::vector<std::uint8_t> out(bits_.size() / 8, 0);
        for (std::size_t i = 0; i < bits_.size(); ++i) {
            if (bits_[i]) {
                out[i / 8] |= static_cast<std::uint8_t>(1U << (7 - i % 8));
            }
        }
        return out;
    }

private:
    std::vector<bool> bits_;
};

} // namespace

namespace qr_detail {

std::vector<std::uint8_t> reedSolomonRemainder(const std::vector<std::uint8_t>& data, const int degree) {
    return remainderWith(data, reedSolomonDivisor(degree));
}

std::uint32_t formatBits(const QrEcc ecc, const int mask) {
    const std::uint32_t data = eccFormatBits(ecc) << 3U | static_cast<std::uint32_t>(mask);
    std::uint32_t       rem  = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1U) ^ ((rem >> 9U) * 0x537U);
    }
    return ((data << 10U) | rem) ^ 0x5412U;
}

std::uint32_t versionBits(const int version) {
    std::uint32_t rem = static_cast<std::uint32_t>(version);
    for (int i = 0; i < 12; ++i) {
        rem = (rem << 1U) ^ ((rem >> 11U) * 0x1F25U);
    }
    return static_cast<std::uint32_t>(version) << 12U | rem;
}

int dataCodewords(const int version, const QrEcc ecc) {
    return rawDataModules(version) / 8
         - kEccCodewordsPerBlock[eccIndex(ecc)][version] * kErrorCorrectionBlocks[eccIndex(ecc)][version];
}

std::vector<int> alignmentPositions(const int version) {
    if (version == 1) {
        return {};
    }
    const int        alignments = version / 7 + 2;
    const int        size       = version * 4 + 17;
    const int        step       = (version * 8 + alignments * 3 + 5) / (alignments * 4 - 4) * 2;
    std::vector<int> result;
    for (int i = 0, position = size - 7; i < alignments - 1; ++i, position -= step) {
        result.insert(result.begin(), position);
    }
    result.insert(result.begin(), 6);
    return result;
}

} // namespace qr_detail

Result<QrCode> QrCode::encodeText(const std::string_view text, const QrEcc minimumEcc, const bool boostEcc) {
    const auto length = text.size();
    int        version = kMinVersion;
    for (;; ++version) {
        if (version > kMaxVersion) {
            return makeError(ErrorCode::invalid_argument, "Text is too long for a QR code");
        }
        const auto capacityBits = static_cast<std::size_t>(qr_detail::dataCodewords(version, minimumEcc)) * 8;
        const auto usedBits     = 4 + static_cast<std::size_t>(byteCountBits(version)) + length * 8;
        if (usedBits <= capacityBits) {
            break;
        }
    }
    const auto usedBits = 4 + static_cast<std::size_t>(byteCountBits(version)) + length * 8;

    QrEcc ecc = minimumEcc;
    if (boostEcc) {
        for (const auto candidate : {QrEcc::medium, QrEcc::quartile, QrEcc::high}) {
            if (eccIndex(candidate) > eccIndex(ecc)
                && usedBits <= static_cast<std::size_t>(qr_detail::dataCodewords(version, candidate)) * 8) {
                ecc = candidate;
            }
        }
    }

    BitBuffer buffer;
    buffer.append(0b0100, 4); // 字节模式
    buffer.append(static_cast<std::uint32_t>(length), byteCountBits(version));
    for (const char c : text) {
        buffer.append(static_cast<std::uint8_t>(c), 8);
    }
    const auto capacityBits = static_cast<std::size_t>(qr_detail::dataCodewords(version, ecc)) * 8;
    buffer.append(0, static_cast<int>(std::min<std::size_t>(4, capacityBits - buffer.size()))); // 终止符
    buffer.append(0, static_cast<int>((8 - buffer.size() % 8) % 8));
    for (std::uint8_t pad = 0xEC; buffer.size() < capacityBits; pad ^= 0xEC ^ 0x11) {
        buffer.append(pad, 8);
    }
    return QrCode(version, ecc, buffer.bytes());
}

QrCode::QrCode(const int version, const QrEcc ecc, const std::vector<std::uint8_t>& dataCodewords)
    : version_(version), size_(version * 4 + 17), ecc_(ecc),
      modules_(static_cast<std::size_t>(size_), std::vector<bool>(static_cast<std::size_t>(size_), false)),
      isFunction_(static_cast<std::size_t>(size_), std::vector<bool>(static_cast<std::size_t>(size_), false)) {
    drawFunctionPatterns();
    drawCodewords(addEccAndInterleave(dataCodewords, version_, ecc_));

    // 依次试 8 种掩码，取罚分最低的（规范 7.8.3）。任何掩码都能被正确解码，罚分只影响识别难度。
    long best = -1;
    for (int candidate = 0; candidate < 8; ++candidate) {
        applyMask(candidate);
        drawFormatBits(candidate);
        const long score = penalty();
        if (best < 0 || score < best) {
            best  = score;
            mask_ = candidate;
        }
        applyMask(candidate); // 异或两次即还原
    }
    applyMask(mask_);
    drawFormatBits(mask_);
}

bool QrCode::module(const int x, const int y) const noexcept {
    return x >= 0 && y >= 0 && x < size_ && y < size_ && modules_[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)];
}

void QrCode::setFunction(const int x, const int y, const bool dark) {
    modules_[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)]    = dark;
    isFunction_[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)] = true;
}

void QrCode::drawFunctionPatterns() {
    for (int i = 0; i < size_; ++i) {
        setFunction(6, i, i % 2 == 0);
        setFunction(i, 6, i % 2 == 0);
    }
    drawFinder(3, 3);
    drawFinder(size_ - 4, 3);
    drawFinder(3, size_ - 4);

    const auto positions = qr_detail::alignmentPositions(version_);
    const auto count     = positions.size();
    for (std::size_t i = 0; i < count; ++i) {
        for (std::size_t j = 0; j < count; ++j) {
            const bool corner = (i == 0 && j == 0) || (i == 0 && j == count - 1) || (i == count - 1 && j == 0);
            if (!corner) {
                drawAlignment(positions[i], positions[j]);
            }
        }
    }
    drawFormatBits(0); // 先占位，选定掩码后重画
    drawVersion();
}

void QrCode::drawFinder(const int x, const int y) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            const int distance = std::max(std::abs(dx), std::abs(dy));
            const int xx = x + dx;
            const int yy = y + dy;
            if (xx >= 0 && xx < size_ && yy >= 0 && yy < size_) {
                setFunction(xx, yy, distance != 2 && distance != 4);
            }
        }
    }
}

void QrCode::drawAlignment(const int x, const int y) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            setFunction(x + dx, y + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
        }
    }
}

void QrCode::drawFormatBits(const int mask) {
    const auto bits = qr_detail::formatBits(ecc_, mask);
    // 左上角附近
    for (int i = 0; i <= 5; ++i) {
        setFunction(8, i, bitAt(bits, i));
    }
    setFunction(8, 7, bitAt(bits, 6));
    setFunction(8, 8, bitAt(bits, 7));
    setFunction(7, 8, bitAt(bits, 8));
    for (int i = 9; i < 15; ++i) {
        setFunction(14 - i, 8, bitAt(bits, i));
    }
    // 右上角与左下角
    for (int i = 0; i < 8; ++i) {
        setFunction(size_ - 1 - i, 8, bitAt(bits, i));
    }
    for (int i = 8; i < 15; ++i) {
        setFunction(8, size_ - 15 + i, bitAt(bits, i));
    }
    setFunction(8, size_ - 8, true); // 固定的深色模块
}

void QrCode::drawVersion() {
    if (version_ < 7) {
        return;
    }
    const auto bits = qr_detail::versionBits(version_);
    for (int i = 0; i < 18; ++i) {
        const bool dark = bitAt(bits, i);
        const int  a    = size_ - 11 + i % 3;
        const int  b    = i / 3;
        setFunction(a, b, dark);
        setFunction(b, a, dark);
    }
}

void QrCode::drawCodewords(const std::vector<std::uint8_t>& codewords) {
    std::size_t index = 0;
    const auto  total = codewords.size() * 8;
    // 从右下角开始，两列一组之字形向上/向下扫描，跳过第 6 列的定时图形
    for (int right = size_ - 1; right >= 1; right -= 2) {
        if (right == 6) {
            right = 5;
        }
        for (int vertical = 0; vertical < size_; ++vertical) {
            for (int j = 0; j < 2; ++j) {
                const int  x      = right - j;
                const bool upward = ((right + 1) & 2) == 0;
                const int  y      = upward ? size_ - 1 - vertical : vertical;
                auto       row    = static_cast<std::size_t>(y);
                auto       column = static_cast<std::size_t>(x);
                if (!isFunction_[row][column] && index < total) {
                    modules_[row][column] = ((codewords[index >> 3U] >> (7 - (index & 7U))) & 1U) != 0;
                    ++index;
                }
                // 剩余位保持浅色（0），随后由掩码处理
            }
        }
    }
}

void QrCode::applyMask(const int mask) {
    for (int y = 0; y < size_; ++y) {
        for (int x = 0; x < size_; ++x) {
            bool invert = false;
            switch (mask) {
                case 0: invert = (x + y) % 2 == 0; break;
                case 1: invert = y % 2 == 0; break;
                case 2: invert = x % 3 == 0; break;
                case 3: invert = (x + y) % 3 == 0; break;
                case 4: invert = (x / 3 + y / 2) % 2 == 0; break;
                case 5: invert = x * y % 2 + x * y % 3 == 0; break;
                case 6: invert = (x * y % 2 + x * y % 3) % 2 == 0; break;
                case 7: invert = ((x + y) % 2 + x * y % 3) % 2 == 0; break;
                default: break;
            }
            auto row    = static_cast<std::size_t>(y);
            auto column = static_cast<std::size_t>(x);
            if (invert && !isFunction_[row][column]) {
                modules_[row][column] = !modules_[row][column];
            }
        }
    }
}

long QrCode::penalty() const {
    long score = 0;
    const auto at = [this](const int x, const int y) { return module(x, y); };

    // 规则 1：行列中连续 5 个以上同色模块
    for (int pass = 0; pass < 2; ++pass) {
        for (int a = 0; a < size_; ++a) {
            int  run   = 0;
            bool color = false;
            for (int b = 0; b < size_; ++b) {
                const bool current = pass == 0 ? at(b, a) : at(a, b);
                if (b > 0 && current == color) {
                    ++run;
                } else {
                    if (run >= 5) {
                        score += 3 + (run - 5);
                    }
                    color = current;
                    run   = 1;
                }
            }
            if (run >= 5) {
                score += 3 + (run - 5);
            }
        }
    }
    // 规则 2：2×2 同色块
    for (int y = 0; y < size_ - 1; ++y) {
        for (int x = 0; x < size_ - 1; ++x) {
            const bool color = at(x, y);
            if (color == at(x + 1, y) && color == at(x, y + 1) && color == at(x + 1, y + 1)) {
                score += 3;
            }
        }
    }
    // 规则 3：类似定位图形的 1:1:3:1:1 图样（两侧带 4 个浅色模块）
    constexpr std::array<bool, 11> patternA{true, false, true, true, true, false, true, false, false, false, false};
    constexpr std::array<bool, 11> patternB{false, false, false, false, true, false, true, true, true, false, true};
    for (int pass = 0; pass < 2; ++pass) {
        for (int a = 0; a < size_; ++a) {
            for (int b = 0; b + 11 <= size_; ++b) {
                bool matchA = true;
                bool matchB = true;
                for (int k = 0; k < 11; ++k) {
                    const bool current = pass == 0 ? at(b + k, a) : at(a, b + k);
                    matchA = matchA && current == patternA[static_cast<std::size_t>(k)];
                    matchB = matchB && current == patternB[static_cast<std::size_t>(k)];
                }
                if (matchA) {
                    score += 40;
                }
                if (matchB) {
                    score += 40;
                }
            }
        }
    }
    // 规则 4：深色模块比例偏离 50%
    long dark = 0;
    for (int y = 0; y < size_; ++y) {
        for (int x = 0; x < size_; ++x) {
            dark += at(x, y) ? 1 : 0;
        }
    }
    const long total = static_cast<long>(size_) * size_;
    const long k     = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
    score += std::max(0L, k) * 10;
    return score;
}

} // namespace nl::ui

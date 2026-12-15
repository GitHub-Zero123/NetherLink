// QR 编码器测试：对照规范与公开教程中的已知数据（Reed–Solomon、格式信息、版本信息、容量），
// 再检查生成符号的固定结构。最终能否被扫码识别，由手机扫描实测确认。
#include "netherlink/ui/qr_code.hpp"
#include "test_support.hpp"

#include <string>

namespace {

using nl::ui::QrCode;
using nl::ui::QrEcc;
namespace detail = nl::ui::qr_detail;

void reedSolomon() {
    // "HELLO WORLD"，版本 1-M 的数据码字与纠错码字（thonky.com QR 教程的示例）
    const std::vector<std::uint8_t> data{32, 91, 11, 120, 209, 114, 220, 77, 67, 64, 236, 17, 236, 17, 236, 17};
    const std::vector<std::uint8_t> expected{196, 35, 39, 119, 235, 215, 231, 226, 93, 23};
    CHECK(detail::reedSolomonRemainder(data, 10) == expected);
}

void formatAndVersionBits() {
    // 规范附录 C 的格式信息表
    CHECK(detail::formatBits(QrEcc::medium, 0) == 0b101010000010010U);
    CHECK(detail::formatBits(QrEcc::low, 0) == 0b111011111000100U);
    CHECK(detail::formatBits(QrEcc::quartile, 7) == 0b010101111101101U);
    CHECK(detail::formatBits(QrEcc::high, 3) == 0b001100111010000U);
    // 附录 D 的版本信息
    CHECK(detail::versionBits(7) == 0b000111110010010100U);
    CHECK(detail::versionBits(40) == 0b101000110001101001U);
}

void capacities() {
    // 规范表 7：数据码字数
    CHECK(detail::dataCodewords(1, QrEcc::low) == 19);
    CHECK(detail::dataCodewords(1, QrEcc::medium) == 16);
    CHECK(detail::dataCodewords(1, QrEcc::high) == 9);
    CHECK(detail::dataCodewords(7, QrEcc::medium) == 124);
    CHECK(detail::dataCodewords(10, QrEcc::medium) == 216);
    CHECK(detail::dataCodewords(40, QrEcc::low) == 2956);
    CHECK(detail::alignmentPositions(1).empty());
    CHECK(detail::alignmentPositions(2) == std::vector<int>({6, 18}));
    CHECK(detail::alignmentPositions(7) == std::vector<int>({6, 22, 38}));
    CHECK(detail::alignmentPositions(32) == std::vector<int>({6, 34, 60, 86, 112, 138}));
}

bool finderAt(const QrCode& qr, const int x0, const int y0) {
    for (int dy = 0; dy < 7; ++dy) {
        for (int dx = 0; dx < 7; ++dx) {
            const bool ring  = dx == 0 || dy == 0 || dx == 6 || dy == 6;
            const bool core  = dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4;
            if (qr.module(x0 + dx, y0 + dy) != (ring || core)) {
                return false;
            }
        }
    }
    return true;
}

void symbolStructure() {
    // 字节模式 1-M 最多 14 字节；超过即升到版本 2
    auto small = QrCode::encodeText(std::string(14, 'a'), QrEcc::medium, false);
    CHECK(small.ok() && small.value().version() == 1 && small.value().size() == 21);
    auto bigger = QrCode::encodeText(std::string(15, 'a'), QrEcc::medium, false);
    CHECK(bigger.ok() && bigger.value().version() == 2);

    const std::string uri = "netherlink://pair?v=1&pk=K3M7Q2XWJ5V4R8T6N9P2D5F7H3L6B8C4Z2Y5W7S9A3E6G8U4J2M5"
                            "&ep=nl+tcp://192.168.1.10:47100&ot=7Q4M2K9X5V3R8T6W";
    auto qr = QrCode::encodeText(uri);
    CHECK(qr.ok());
    if (!qr.ok()) {
        return;
    }
    const auto& code = qr.value();
    CHECK(code.size() == code.version() * 4 + 17);
    CHECK(finderAt(code, 0, 0));
    CHECK(finderAt(code, code.size() - 7, 0));
    CHECK(finderAt(code, 0, code.size() - 7));
    CHECK(code.module(8, code.size() - 8)); // 固定深色模块
    bool timing = true;
    for (int i = 8; i < code.size() - 8; ++i) {
        timing = timing && code.module(i, 6) == (i % 2 == 0) && code.module(6, i) == (i % 2 == 0);
    }
    CHECK(timing);

    // 两份格式信息一致，并能解出所用的纠错等级与掩码
    std::uint32_t first  = 0;
    std::uint32_t second = 0;
    for (int i = 0; i <= 5; ++i) first |= static_cast<std::uint32_t>(code.module(8, i)) << i;
    first |= static_cast<std::uint32_t>(code.module(8, 7)) << 6;
    first |= static_cast<std::uint32_t>(code.module(8, 8)) << 7;
    first |= static_cast<std::uint32_t>(code.module(7, 8)) << 8;
    for (int i = 9; i < 15; ++i) first |= static_cast<std::uint32_t>(code.module(14 - i, 8)) << i;
    for (int i = 0; i < 8; ++i) second |= static_cast<std::uint32_t>(code.module(code.size() - 1 - i, 8)) << i;
    for (int i = 8; i < 15; ++i) second |= static_cast<std::uint32_t>(code.module(8, code.size() - 15 + i)) << i;
    CHECK(first == second);
    CHECK(first == detail::formatBits(code.ecc(), code.mask()));

    // 相同输入得到相同符号
    auto again = QrCode::encodeText(uri);
    bool same  = again.ok() && again.value().size() == code.size();
    for (int y = 0; same && y < code.size(); ++y) {
        for (int x = 0; x < code.size(); ++x) {
            same = same && again.value().module(x, y) == code.module(x, y);
        }
    }
    CHECK(same);

    CHECK(!QrCode::encodeText(std::string(3000, 'x'), QrEcc::low).ok()); // 超过版本 40 的容量
}

} // namespace

int main() {
    reedSolomon();
    formatAndVersionBits();
    capacities();
    symbolStructure();
    return nl::test::finish("qr_tests");
}

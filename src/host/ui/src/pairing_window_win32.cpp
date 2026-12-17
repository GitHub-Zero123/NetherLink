// 配对窗口的 Windows 实现：Win32 窗口 + Direct2D/DirectWrite 绘制，DWM 提供圆角与阴影。
// 绘制代码与窗口无关（paintPairing），既画到窗口，也能离屏画到 WIC 位图导出 PNG。

#include "netherlink/ui/pairing_window.hpp"
#include "netherlink/ui/qr_code.hpp"

#include <windows.h>
#include <d2d1_1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace nl::ui {

namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr float kWidth  = 400.0F;
constexpr float kHeight = 628.0F;
constexpr float kPi     = 3.14159265F;

constexpr UINT kMsgUpdate = WM_APP + 1;
constexpr UINT kMsgClose  = WM_APP + 2;
constexpr UINT_PTR kAnimationTimer = 1;
constexpr UINT_PTR kAutoCloseTimer = 2;

std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length);
    return out;
}

D2D1_COLOR_F rgb(const UINT32 hex, const float alpha = 1.0F) {
    return D2D1::ColorF(hex, alpha);
}

bool systemUsesLightTheme() {
    DWORD value = 1;
    DWORD size  = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value != 0;
}

bool resolveDark(const Theme theme) {
    return theme == Theme::dark || (theme == Theme::system && !systemUsesLightTheme());
}

struct Palette {
    D2D1_COLOR_F background;
    D2D1_COLOR_F text;
    D2D1_COLOR_F secondary;
    D2D1_COLOR_F tile;
    D2D1_COLOR_F tileBorder;
    D2D1_COLOR_F hover;
    D2D1_COLOR_F accent;   // 系统主题色
    D2D1_COLOR_F onAccent; // 主题色上的文字
    D2D1_COLOR_F success;
    D2D1_COLOR_F warning;
    D2D1_COLOR_F shadow;
};

D2D1_COLOR_F mix(const D2D1_COLOR_F a, const D2D1_COLOR_F b, const float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0F);
}

// 读取 Windows 的主题色（设置 → 个性化 → 颜色），读不到时用 Windows 11 默认的蓝色。
std::optional<D2D1_COLOR_F> systemAccent() {
    DWORD value = 0;
    DWORD size  = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", RRF_RT_REG_DWORD,
                     nullptr, &value, &size) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    // 存储格式为 0xAABBGGRR
    const auto channel = [value](const int shift) { return static_cast<float>((value >> shift) & 0xFFU) / 255.0F; };
    return D2D1::ColorF(channel(0), channel(8), channel(16), 1.0F);
}

// 配色参照 Windows 11 原生控件：中性灰底，强调色只用系统主题色，不用渐变和光晕。
Palette makePalette(const bool dark) {
    const auto accent = systemAccent();
    if (dark) {
        // 深色模式下 Windows 使用主题色的浅色变体，文字用深色
        const auto base = accent.value_or(rgb(0x0067C0));
        return {rgb(0x202020), rgb(0xFFFFFF), rgb(0x9D9D9D), rgb(0x2B2B2B), rgb(0x3B3B3B), rgb(0xFFFFFF, 0.06F),
                mix(base, rgb(0xFFFFFF), 0.45F), rgb(0x000000), rgb(0x6CCB5F), rgb(0xFCE100), rgb(0x000000, 0.30F)};
    }
    const auto base = accent.value_or(rgb(0x0067C0));
    return {rgb(0xF3F3F3), rgb(0x1B1B1B), rgb(0x5F5F5F), rgb(0xFFFFFF), rgb(0xE0E0E0), rgb(0x000000, 0.04F),
            mix(base, rgb(0x000000), 0.10F), rgb(0xFFFFFF), rgb(0x0F7B0F), rgb(0x9D5D00), rgb(0x000000, 0.05F)};
}

// 布局常量（DIP）
const D2D1_RECT_F kCloseButton  = D2D1::RectF(kWidth - 48.0F, 14.0F, kWidth - 16.0F, 46.0F);
const D2D1_RECT_F kQrCard       = D2D1::RectF((kWidth - 236.0F) / 2, 132.0F, (kWidth + 236.0F) / 2, 368.0F);
const D2D1_RECT_F kActionButton = D2D1::RectF((kWidth - 168.0F) / 2, 566.0F, (kWidth + 168.0F) / 2, 604.0F);

enum class Hit { none, close, action, caption };

Hit hitTest(const float x, const float y) {
    const auto inside = [x, y](const D2D1_RECT_F& r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
    if (inside(kCloseButton)) {
        return Hit::close;
    }
    if (inside(kActionButton)) {
        return Hit::action;
    }
    return y < 120.0F ? Hit::caption : Hit::none;
}

// 绘制所需的全部设备无关资源
struct TextStyles {
    ComPtr<IDWriteTextFormat> title;
    ComPtr<IDWriteTextFormat> brand;
    ComPtr<IDWriteTextFormat> body;
    ComPtr<IDWriteTextFormat> caption;
    ComPtr<IDWriteTextFormat> label;
    ComPtr<IDWriteTextFormat> digit;
    ComPtr<IDWriteTextFormat> button;
    ComPtr<IDWriteTextFormat> logo;
    ComPtr<IDWriteTextFormat> overlay;
};

std::wstring pickFontFamily(IDWriteFactory* factory) {
    ComPtr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(factory->GetSystemFontCollection(&fonts, FALSE))) {
        for (const wchar_t* candidate : {L"Segoe UI Variable Display", L"Segoe UI Variable Text", L"Segoe UI"}) {
            UINT32 index  = 0;
            BOOL   exists = FALSE;
            if (SUCCEEDED(fonts->FindFamilyName(candidate, &index, &exists)) && exists) {
                return candidate;
            }
        }
    }
    return L"Segoe UI";
}

HRESULT makeFormat(IDWriteFactory* factory, const std::wstring& family, const float size, const DWRITE_FONT_WEIGHT weight,
                   const DWRITE_TEXT_ALIGNMENT align, ComPtr<IDWriteTextFormat>& out) {
    HRESULT hr = factory->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out);
    if (SUCCEEDED(hr)) {
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return hr;
}

HRESULT makeTextStyles(IDWriteFactory* factory, TextStyles& styles) {
    const auto family = pickFontFamily(factory);
    const auto center = DWRITE_TEXT_ALIGNMENT_CENTER;
    const auto left   = DWRITE_TEXT_ALIGNMENT_LEADING;
    HRESULT    hr     = S_OK;
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 20.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, left, styles.title);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 12.0F, DWRITE_FONT_WEIGHT_NORMAL, left, styles.brand);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 13.0F, DWRITE_FONT_WEIGHT_NORMAL, center, styles.body);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 12.0F, DWRITE_FONT_WEIGHT_NORMAL, center, styles.caption);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 12.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, center, styles.label);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 30.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, center, styles.digit);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 13.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, center, styles.button);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 19.0F, DWRITE_FONT_WEIGHT_BOLD, center, styles.logo);
    if (SUCCEEDED(hr)) hr = makeFormat(factory, family, 16.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, center, styles.overlay);
    return hr;
}

struct PaintState {
    PairingView               view;
    const QrCode*             qr = nullptr;
    Palette                   palette{};
    bool                      dark = false;
    Hit                       hover = Hit::none;
    float                     spinner = 0.0F;     // 弧度
    std::chrono::seconds      remaining{0};
    float                     pixelsPerDip = 1.0F; // 二维码对齐到设备像素
    bool                      roundedBackground = false; // 离屏导出时自己画圆角
};

class Painter {
public:
    Painter(ID2D1RenderTarget* target, IDWriteFactory* dwrite, const TextStyles& styles, const PaintState& state)
        : rt_(target), dwrite_(dwrite), styles_(styles), s_(state) {}

    void paint() {
        rt_->Clear(D2D1::ColorF(0, 0.0F));
        background();
        header();
        instructions();
        qrCard();
        confirmCode();
        details();
        statusPill();
        actionButton();
    }

private:
    ComPtr<ID2D1SolidColorBrush> brush(const D2D1_COLOR_F& color) {
        ComPtr<ID2D1SolidColorBrush> b;
        rt_->CreateSolidColorBrush(color, &b);
        return b;
    }

    void text(const std::wstring& value, IDWriteTextFormat* format, const D2D1_RECT_F& rect, const D2D1_COLOR_F& color) {
        rt_->DrawText(value.c_str(), static_cast<UINT32>(value.size()), format, rect, brush(color).Get(),
                      D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }

    float measure(const std::wstring& value, IDWriteTextFormat* format) {
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite_->CreateTextLayout(value.c_str(), static_cast<UINT32>(value.size()), format, 1000.0F, 100.0F, &layout))) {
            return 0.0F;
        }
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return metrics.widthIncludingTrailingWhitespace;
    }

    void background() {
        const auto full = D2D1::RectF(0, 0, kWidth, kHeight);
        auto       fill = brush(s_.palette.background);
        if (s_.roundedBackground) {
            const auto shape = D2D1::RoundedRect(full, 8.0F, 8.0F);
            rt_->FillRoundedRectangle(shape, fill.Get());
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5F, 0.5F, kWidth - 0.5F, kHeight - 0.5F), 8.0F, 8.0F),
                                      brush(s_.palette.tileBorder).Get(), 1.0F);
        } else {
            rt_->FillRectangle(full, fill.Get());
        }
    }

    // 标志：中性底色上的线条图标，一台显示器加一部叠在右下角的手机，表示"电脑连手机"。
    void deviceGlyph(const D2D1_RECT_F& mark) {
        const auto& p = s_.palette;
        rt_->FillRoundedRectangle(D2D1::RoundedRect(mark, 8.0F, 8.0F), brush(p.tile).Get());
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(mark, 8.0F, 8.0F), brush(p.tileBorder).Get(), 1.0F);

        ComPtr<ID2D1Factory> factory;
        rt_->GetFactory(&factory);
        ComPtr<ID2D1StrokeStyle> round;
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                               D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                   nullptr, 0, &round);
        auto        stroke = brush(p.accent);
        const float x      = mark.left;
        const float y      = mark.top;
        constexpr float kStroke = 1.6F;

        // 显示器与底座
        const auto screen = D2D1::RectF(x + 8.0F, y + 10.5F, x + 28.0F, y + 24.5F);
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(screen, 2.0F, 2.0F), stroke.Get(), kStroke, round.Get());
        rt_->DrawLine({x + 18.0F, y + 24.5F}, {x + 18.0F, y + 28.5F}, stroke.Get(), kStroke, round.Get());
        rt_->DrawLine({x + 13.5F, y + 28.5F}, {x + 22.5F, y + 28.5F}, stroke.Get(), kStroke, round.Get());

        // 手机：先用底色挖出一圈，再描边，压在显示器右下角
        const auto phone  = D2D1::RectF(x + 23.0F, y + 15.5F, x + 32.0F, y + 30.5F);
        const auto cutout = D2D1::RectF(phone.left - 2.2F, phone.top - 2.2F, phone.right + 2.2F, phone.bottom + 2.2F);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(cutout, 3.5F, 3.5F), brush(p.tile).Get());
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(phone, 2.0F, 2.0F), stroke.Get(), kStroke, round.Get());
        rt_->DrawLine({x + 26.5F, y + 27.5F}, {x + 28.5F, y + 27.5F}, stroke.Get(), kStroke, round.Get());
    }

    void header() {
        const auto& p = s_.palette;
        deviceGlyph(D2D1::RectF(24.0F, 24.0F, 64.0F, 64.0F));

        std::wstring title = L"连接手机";
        if (s_.view.state == PairingState::paired) {
            title = L"已连接";
        } else if (s_.view.state == PairingState::expired) {
            title = L"配对已过期";
        }
        text(title, styles_.title.Get(), D2D1::RectF(78.0F, 22.0F, 330.0F, 46.0F), p.text);
        text(L"NetherLink · 首次配对", styles_.brand.Get(), D2D1::RectF(78.0F, 46.0F, 330.0F, 64.0F), p.secondary);

        // 关闭按钮
        if (s_.hover == Hit::close) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(kCloseButton, 6.0F, 6.0F), brush(p.hover).Get());
        }
        const float cx = (kCloseButton.left + kCloseButton.right) / 2;
        const float cy = (kCloseButton.top + kCloseButton.bottom) / 2;
        auto        stroke = brush(p.secondary);
        rt_->DrawLine({cx - 5, cy - 5}, {cx + 5, cy + 5}, stroke.Get(), 1.4F);
        rt_->DrawLine({cx - 5, cy + 5}, {cx + 5, cy - 5}, stroke.Get(), 1.4F);
    }

    void instructions() {
        std::wstring first  = L"在手机上打开 NetherLink，扫描二维码";
        std::wstring second = L"或在手机上输入下方的 6 位配对码";
        if (s_.view.state == PairingState::paired) {
            first  = L"配对完成，这台电脑已记住这部手机";
            second = L"之后会自动重连，不需要再次操作";
        } else if (s_.view.state == PairingState::expired) {
            first  = L"配对窗口已关闭";
            second = L"回到 AI 对话中重新发起配对";
        }
        text(first, styles_.body.Get(), D2D1::RectF(16.0F, 84.0F, kWidth - 16.0F, 104.0F), s_.palette.text);
        text(second, styles_.caption.Get(), D2D1::RectF(16.0F, 104.0F, kWidth - 16.0F, 122.0F), s_.palette.secondary);
    }

    void qrCard() {
        const auto& p = s_.palette;
        // 柔和阴影：几层逐渐扩大的半透明圆角矩形
        for (int i = 6; i >= 1; --i) {
            const float spread = static_cast<float>(i) * 2.0F;
            auto        shadow = D2D1::RectF(kQrCard.left - spread, kQrCard.top - spread + 6.0F, kQrCard.right + spread,
                                             kQrCard.bottom + spread + 6.0F);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(shadow, 12.0F + spread, 12.0F + spread),
                                      brush(D2D1::ColorF(p.shadow.r, p.shadow.g, p.shadow.b, p.shadow.a / 6.0F)).Get());
        }
        // 二维码始终画在白底上，深色主题下也能被相机识别
        rt_->FillRoundedRectangle(D2D1::RoundedRect(kQrCard, 12.0F, 12.0F), brush(D2D1::ColorF(D2D1::ColorF::White)).Get());
        if (!s_.dark) {
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(kQrCard, 12.0F, 12.0F), brush(p.tileBorder).Get(), 1.0F);
        }

        if (s_.view.state == PairingState::paired) {
            successMark();
            return;
        }
        if (s_.qr != nullptr) {
            qrModules();
        }
        if (s_.view.state == PairingState::expired) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(kQrCard, 12.0F, 12.0F), brush(D2D1::ColorF(0xFFFFFF, 0.88F)).Get());
            text(L"已过期", styles_.overlay.Get(), kQrCard, rgb(0x52525B));
        }
    }

    void qrModules() {
        const int   count     = s_.qr->size() + 8; // 两侧各 4 个模块的静区
        const float available = (kQrCard.right - kQrCard.left) - 20.0F;
        // 模块边长取整数个设备像素，避免相邻模块之间出现缝隙
        const float devicePixels = std::floor(available * s_.pixelsPerDip / static_cast<float>(count));
        const float module       = std::max(1.0F, devicePixels) / s_.pixelsPerDip;
        const float total        = module * static_cast<float>(count);
        const float originX = std::round(((kQrCard.left + kQrCard.right) / 2 - total / 2) * s_.pixelsPerDip) / s_.pixelsPerDip;
        const float originY = std::round(((kQrCard.top + kQrCard.bottom) / 2 - total / 2) * s_.pixelsPerDip) / s_.pixelsPerDip;

        auto dark = brush(rgb(0x111118));
        const auto previous = rt_->GetAntialiasMode();
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        for (int y = 0; y < s_.qr->size(); ++y) {
            int x = 0;
            while (x < s_.qr->size()) {
                if (!s_.qr->module(x, y)) {
                    ++x;
                    continue;
                }
                int run = x;
                while (run < s_.qr->size() && s_.qr->module(run, y)) {
                    ++run;
                }
                const float left = originX + module * static_cast<float>(x + 4);
                const float top  = originY + module * static_cast<float>(y + 4);
                rt_->FillRectangle(D2D1::RectF(left, top, left + module * static_cast<float>(run - x), top + module), dark.Get());
                x = run;
            }
        }
        rt_->SetAntialiasMode(previous);
    }

    void successMark() {
        const auto& p  = s_.palette;
        const float cx = (kQrCard.left + kQrCard.right) / 2;
        const float cy = (kQrCard.top + kQrCard.bottom) / 2 - 10.0F;
        rt_->FillEllipse(D2D1::Ellipse({cx, cy}, 48.0F, 48.0F), brush(D2D1::ColorF(p.success.r, p.success.g, p.success.b, 0.15F)).Get());
        rt_->FillEllipse(D2D1::Ellipse({cx, cy}, 34.0F, 34.0F), brush(p.success).Get());
        ComPtr<ID2D1Factory> factory;
        rt_->GetFactory(&factory);
        ComPtr<ID2D1PathGeometry> check;
        factory->CreatePathGeometry(&check);
        ComPtr<ID2D1GeometrySink> sink;
        check->Open(&sink);
        sink->BeginFigure({cx - 14.0F, cy + 1.0F}, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine({cx - 4.0F, cy + 11.0F});
        sink->AddLine({cx + 15.0F, cy - 10.0F});
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        ComPtr<ID2D1StrokeStyle> round;
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                               D2D1_LINE_JOIN_ROUND), nullptr, 0, &round);
        rt_->DrawGeometry(check.Get(), brush(D2D1::ColorF(D2D1::ColorF::White)).Get(), 5.0F, round.Get());
        const auto name = s_.view.deviceName.empty() ? std::wstring(L"手机") : widen(s_.view.deviceName);
        text(name, styles_.overlay.Get(), D2D1::RectF(kQrCard.left, cy + 52.0F, kQrCard.right, cy + 80.0F), rgb(0x18181F));
    }

    void confirmCode() {
        const auto& p = s_.palette;
        text(L"配对码", styles_.label.Get(), D2D1::RectF(0, 382.0F, kWidth, 400.0F), p.secondary);
        const auto  digits = widen(s_.view.code);
        // 4 位以内用大号方块；6 位配对码收窄，保证整行放得下
        const bool  compact = digits.size() > 4;
        const float tileW  = compact ? 44.0F : 52.0F;
        const float tileH  = 60.0F;
        const float gap    = compact ? 8.0F : 10.0F;
        const float width  = static_cast<float>(digits.size()) * tileW + static_cast<float>(std::max<std::size_t>(digits.size(), 1) - 1) * gap;
        float       x      = (kWidth - width) / 2;
        const float alpha  = s_.view.state == PairingState::expired ? 0.45F : 1.0F;
        for (const wchar_t digit : digits) {
            const auto tile = D2D1::RectF(x, 406.0F, x + tileW, 406.0F + tileH);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(tile, 8.0F, 8.0F), brush(D2D1::ColorF(p.tile.r, p.tile.g, p.tile.b, p.tile.a * alpha)).Get());
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(tile, 8.0F, 8.0F), brush(p.tileBorder).Get(), 1.0F);
            text(std::wstring(1, digit), styles_.digit.Get(), tile, D2D1::ColorF(p.text.r, p.text.g, p.text.b, alpha));
            x += tileW + gap;
        }
    }

    void details() {
        std::wstring line = widen(s_.view.pcName);
        if (!s_.view.address.empty()) {
            line += L"  ·  " + widen(s_.view.address);
        }
        text(line, styles_.caption.Get(), D2D1::RectF(16.0F, 476.0F, kWidth - 16.0F, 494.0F), s_.palette.secondary);
    }

    void statusPill() {
        const auto&  p = s_.palette;
        std::wstring label;
        D2D1_COLOR_F dot = p.accent;
        if (s_.view.state == PairingState::waiting) {
            const auto seconds = std::max<long long>(0, s_.remaining.count());
            wchar_t    buffer[32];
            swprintf_s(buffer, L"  ·  %lld:%02lld", seconds / 60, seconds % 60);
            label = std::wstring(L"等待手机确认") + buffer;
        } else if (s_.view.state == PairingState::paired) {
            label = L"已配对，窗口即将关闭";
            dot   = p.success;
        } else {
            label = L"已超时，请重新发起配对";
            dot   = p.warning;
        }
        const float textWidth = measure(label, styles_.caption.Get());
        const float width     = textWidth + 58.0F;
        const auto  pill      = D2D1::RectF((kWidth - width) / 2, 510.0F, (kWidth + width) / 2, 544.0F);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(pill, 17.0F, 17.0F), brush(p.tile).Get());
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(pill, 17.0F, 17.0F), brush(p.tileBorder).Get(), 1.0F);

        const D2D1_POINT_2F center{pill.left + 22.0F, (pill.top + pill.bottom) / 2};
        if (s_.view.state == PairingState::waiting) {
            spinner(center, 7.0F);
        } else {
            rt_->FillEllipse(D2D1::Ellipse(center, 4.5F, 4.5F), brush(dot).Get());
        }
        auto format = styles_.caption.Get();
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        text(label, format, D2D1::RectF(pill.left + 38.0F, pill.top, pill.right, pill.bottom), p.text);
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void spinner(const D2D1_POINT_2F center, const float radius) {
        const auto& p = s_.palette;
        rt_->DrawEllipse(D2D1::Ellipse(center, radius, radius), brush(D2D1::ColorF(p.accent.r, p.accent.g, p.accent.b, 0.22F)).Get(), 2.2F);
        ComPtr<ID2D1Factory> factory;
        rt_->GetFactory(&factory);
        ComPtr<ID2D1PathGeometry> arc;
        factory->CreatePathGeometry(&arc);
        ComPtr<ID2D1GeometrySink> sink;
        arc->Open(&sink);
        const float start = s_.spinner;
        const float end   = start + kPi * 0.6F;
        sink->BeginFigure({center.x + radius * std::cos(start), center.y + radius * std::sin(start)}, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment({center.x + radius * std::cos(end), center.y + radius * std::sin(end)},
                                      D2D1::SizeF(radius, radius), 0.0F, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        ComPtr<ID2D1StrokeStyle> round;
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &round);
        rt_->DrawGeometry(arc.Get(), brush(p.accent).Get(), 2.2F, round.Get());
    }

    void actionButton() {
        const auto& p     = s_.palette;
        const bool  hover = s_.hover == Hit::action;
        const auto  shape = D2D1::RoundedRect(kActionButton, 6.0F, 6.0F);
        if (s_.view.state == PairingState::waiting) {
            rt_->FillRoundedRectangle(shape, brush(hover ? p.hover : D2D1::ColorF(0, 0.0F)).Get());
            rt_->DrawRoundedRectangle(shape, brush(p.tileBorder).Get(), 1.0F);
            text(L"取消配对", styles_.button.Get(), kActionButton, p.text);
        } else {
            rt_->FillRoundedRectangle(shape, brush(hover ? mix(p.accent, s_.dark ? rgb(0x000000) : rgb(0xFFFFFF), 0.10F) : p.accent).Get());
            text(L"关闭", styles_.button.Get(), kActionButton, p.onAccent);
        }
    }

    ID2D1RenderTarget* rt_;
    IDWriteFactory*    dwrite_;
    const TextStyles&  styles_;
    const PaintState&  s_;
};

// ---- 窗口 ------------------------------------------------------------------

class Win32PairingWindow final : public PairingWindow {
public:
    Win32PairingWindow(PairingView view, Theme theme, std::function<void()> onCancel)
        : view_(std::move(view)), theme_(theme), onCancel_(std::move(onCancel)) {}

    ~Win32PairingWindow() override {
        close();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    Result<void> start() {
        std::promise<Result<void>> ready;
        auto                       future = ready.get_future();
        thread_ = std::thread([this, &ready] { run(ready); });
        return future.get();
    }

    void update(PairingView view) override {
        {
            std::lock_guard lock(mutex_);
            pending_ = std::move(view);
        }
        if (const HWND hwnd = hwnd_.load(); hwnd != nullptr) {
            PostMessageW(hwnd, kMsgUpdate, 0, 0);
        }
    }

    void close() override {
        if (const HWND hwnd = hwnd_.load(); hwnd != nullptr) {
            PostMessageW(hwnd, kMsgClose, 0, 0);
        }
    }

    void waitClosed() override {
        std::unique_lock lock(mutex_);
        closedCv_.wait(lock, [this] { return closed_; });
    }

private:
    void run(std::promise<Result<void>>& ready) {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        const bool comOwned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        auto cleanupCom = [&] {
            styles_ = {};
            target_.Reset();
            dwrite_.Reset();
            d2d_.Reset();
            if (comOwned) {
                CoUninitialize();
            }
        };
        auto failed = [&](const char* what) {
            cleanupCom();
            ready.set_value(makeError(ErrorCode::internal_error, std::string("Cannot open the pairing window: ") + what));
            markClosed();
        };
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))
            || FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))
            || FAILED(makeTextStyles(dwrite_.Get(), styles_))) {
            failed("Direct2D/DirectWrite unavailable");
            return;
        }
        auto qr = QrCode::encodeText(view_.pairUri);
        if (qr) {
            qr_.emplace(std::move(qr).value());
        }
        deadline_ = Clock::now() + view_.remaining;

        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW     wc{sizeof(wc)};
        wc.lpfnWndProc   = &Win32PairingWindow::windowProc;
        wc.hInstance     = instance;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"NetherLinkPairingWindow";
        wc.hIcon         = LoadIconW(nullptr, IDI_APPLICATION);
        RegisterClassExW(&wc);

        // 放在鼠标所在显示器的中央
        POINT cursor{};
        GetCursorPos(&cursor);
        const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO    info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);
        UINT dpiX = 96;
        UINT dpiY = 96;
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (const HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
            if (const auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"))) {
                fn(monitor, 0, &dpiX, &dpiY);
            }
            FreeLibrary(shcore);
        }
        const float scale  = static_cast<float>(dpiX) / 96.0F;
        const int   width  = static_cast<int>(std::lround(kWidth * scale));
        const int   height = static_cast<int>(std::lround(kHeight * scale));
        const auto& work   = info.rcWork;
        const int   x      = work.left + (work.right - work.left - width) / 2;
        const int   y      = work.top + (work.bottom - work.top - height) / 2;

        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_APPWINDOW, wc.lpszClassName, L"NetherLink 配对",
                                WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, x, y, width, height, nullptr,
                                nullptr, instance, this);
        if (hwnd_ == nullptr) {
            failed("CreateWindowEx failed");
            return;
        }
        applyWindowStyle();
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd_);
        SetTimer(hwnd_, kAnimationTimer, 16, nullptr);
        ready.set_value({});

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        hwnd_ = nullptr;
        cleanupCom();
        markClosed();
    }

    void markClosed() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        closedCv_.notify_all();
    }

    void applyWindowStyle() {
        const BOOL dark = resolveDark(theme_) ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
        const int round = 2; // DWMWCP_ROUND（Windows 11）
        DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
        const MARGINS margins{0, 0, 1, 0}; // 保留 DWM 阴影
        DwmExtendFrameIntoClientArea(hwnd_, &margins);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<Win32PairingWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self == nullptr) {
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }
        return self->handle(hwnd, message, wParam, lParam);
    }

    D2D1_POINT_2F toDip(const LPARAM lParam, const bool screen) const {
        POINT point{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        if (screen) {
            ScreenToClient(hwnd_, &point);
        }
        const float scale = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.0F;
        return {static_cast<float>(point.x) / scale, static_cast<float>(point.y) / scale};
    }

    LRESULT handle(HWND hwnd, const UINT message, const WPARAM wParam, const LPARAM lParam) {
        switch (message) {
            case WM_NCCALCSIZE:
                if (wParam == TRUE) {
                    return 0; // 整个窗口都是客户区，标题栏自己画
                }
                break;
            case WM_NCHITTEST: {
                const auto point = toDip(lParam, true);
                return hitTest(point.x, point.y) == Hit::caption ? HTCAPTION : HTCLIENT;
            }
            case WM_MOUSEMOVE: {
                const auto point = toDip(lParam, false);
                setHover(hitTest(point.x, point.y));
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
                return 0;
            }
            case WM_MOUSELEAVE:
                setHover(Hit::none);
                return 0;
            case WM_LBUTTONUP: {
                const auto point = toDip(lParam, false);
                const auto hit   = hitTest(point.x, point.y);
                if (hit == Hit::close || hit == Hit::action) {
                    userClose();
                }
                return 0;
            }
            case WM_KEYDOWN:
                if (wParam == VK_ESCAPE) {
                    userClose();
                }
                return 0;
            case WM_SETCURSOR:
                if (LOWORD(lParam) == HTCLIENT && (hover_ == Hit::close || hover_ == Hit::action)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                break;
            case WM_TIMER:
                if (wParam == kAutoCloseTimer) {
                    DestroyWindow(hwnd);
                    return 0;
                }
                spinner_ = std::fmod(spinner_ + 0.11F, 2.0F * kPi);
                InvalidateRect(hwnd, nullptr, FALSE);
                if (view_.state == PairingState::waiting && Clock::now() >= deadline_) {
                    view_.state = PairingState::expired;
                }
                if (view_.state != PairingState::waiting) {
                    KillTimer(hwnd, kAnimationTimer);
                }
                return 0;
            case kMsgUpdate: {
                std::optional<PairingView> next;
                {
                    std::lock_guard lock(mutex_);
                    next.swap(pending_);
                }
                if (next) {
                    if (next->pairUri != view_.pairUri) {
                        auto qr = QrCode::encodeText(next->pairUri);
                        qr_.reset();
                        if (qr) {
                            qr_.emplace(std::move(qr).value());
                        }
                    }
                    deadline_ = Clock::now() + next->remaining;
                    view_     = std::move(*next);
                    if (view_.state == PairingState::waiting) {
                        SetTimer(hwnd, kAnimationTimer, 16, nullptr);
                    } else if (view_.state == PairingState::paired) {
                        SetTimer(hwnd, kAutoCloseTimer, 2500, nullptr);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case kMsgClose:
                DestroyWindow(hwnd);
                return 0;
            case WM_DPICHANGED: {
                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                             suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
                target_.Reset();
                return 0;
            }
            case WM_SIZE:
                if (target_ && wParam != SIZE_MINIMIZED) {
                    const UINT32 width  = LOWORD(lParam);
                    const UINT32 height = HIWORD(lParam);
                    if (width > 0 && height > 0) {
                        target_->Resize(D2D1::SizeU(width, height));
                    }
                }
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_CLOSE:
                userClose();
                return 0;
            case WM_PAINT:
                paint();
                ValidateRect(hwnd, nullptr);
                return 0;
            case WM_DESTROY:
                hwnd_ = nullptr;
                PostQuitMessage(0);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void setHover(const Hit hit) {
        const auto effective = hit == Hit::caption ? Hit::none : hit;
        if (effective != hover_) {
            hover_ = effective;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void userClose() {
        if (view_.state == PairingState::waiting) {
            if (auto cancel = std::exchange(onCancel_, {})) {
                cancel();
            }
        }
        if (const HWND hwnd = hwnd_.load(); hwnd != nullptr) {
            DestroyWindow(hwnd);
        }
    }

    void paint() {
        const HWND hwnd = hwnd_.load();
        if (hwnd == nullptr || IsIconic(hwnd)) {
            return;
        }
        RECT client{};
        if (!GetClientRect(hwnd, &client) || client.right <= 0 || client.bottom <= 0) {
            return;
        }
        const UINT dpi = GetDpiForWindow(hwnd);
        if (!target_) {
            const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                                                            static_cast<float>(dpi), static_cast<float>(dpi));
            if (FAILED(d2d_->CreateHwndRenderTarget(props,
                                                    D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(
                                                        static_cast<UINT32>(client.right), static_cast<UINT32>(client.bottom))),
                                                    &target_))) {
                return;
            }
            target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        if ((target_->CheckWindowState() & D2D1_WINDOW_STATE_OCCLUDED) != 0) {
            return;
        }
        PaintState state;
        state.view         = view_;
        state.qr           = qr_ ? &*qr_ : nullptr;
        state.dark         = resolveDark(theme_);
        state.palette      = makePalette(state.dark);
        state.hover        = hover_;
        state.spinner      = spinner_;
        state.remaining    = std::chrono::duration_cast<std::chrono::seconds>(deadline_ - Clock::now() + std::chrono::milliseconds(999));
        state.pixelsPerDip = static_cast<float>(dpi) / 96.0F;
        target_->BeginDraw();
        Painter(target_.Get(), dwrite_.Get(), styles_, state).paint();
        if (target_->EndDraw() == D2DERR_RECREATE_TARGET) {
            target_.Reset();
        }
    }

    PairingView                    view_;
    Theme                          theme_;
    std::function<void()>          onCancel_;
    std::thread                    thread_;
    std::atomic<HWND>              hwnd_{nullptr};
    ComPtr<ID2D1Factory>           d2d_;
    ComPtr<IDWriteFactory>         dwrite_;
    ComPtr<ID2D1HwndRenderTarget>  target_;
    TextStyles                     styles_;
    std::optional<QrCode>          qr_;
    Clock::time_point              deadline_{};
    Hit                            hover_   = Hit::none;
    float                          spinner_ = 0.0F;
    std::mutex                     mutex_;
    std::condition_variable        closedCv_;
    std::optional<PairingView>     pending_;
    bool                           closed_ = false;
};

} // namespace

Result<std::unique_ptr<PairingWindow>> PairingWindow::open(PairingView view, const Theme theme, std::function<void()> onCancel) {
    auto window  = std::make_unique<Win32PairingWindow>(std::move(view), theme, std::move(onCancel));
    auto started = window->start();
    if (!started) {
        return std::move(started).error();
    }
    return std::unique_ptr<PairingWindow>(std::move(window));
}

Result<void> renderPairingPng(const PairingView& view, const Theme theme, const std::filesystem::path& file, const float scale) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool    owned = SUCCEEDED(init);
    auto fail = [&](const char* what) -> Result<void> {
        if (owned) {
            CoUninitialize();
        }
        return makeError(ErrorCode::internal_error, std::string("Cannot render the pairing window: ") + what);
    };
    {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<ID2D1Factory>       d2d;
        ComPtr<IDWriteFactory>     dwrite;
        TextStyles                 styles;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))
            || FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))
            || FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))
            || FAILED(makeTextStyles(dwrite.Get(), styles))) {
            return fail("graphics components unavailable");
        }
        const auto width  = static_cast<UINT>(std::lround(kWidth * scale));
        const auto height = static_cast<UINT>(std::lround(kHeight * scale));
        ComPtr<IWICBitmap> bitmap;
        if (FAILED(wic->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap))) {
            return fail("CreateBitmap");
        }
        ComPtr<ID2D1RenderTarget> target;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                        96.0F * scale, 96.0F * scale);
        if (FAILED(d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, &target))) {
            return fail("CreateWicBitmapRenderTarget");
        }
        std::optional<QrCode> qr;
        if (auto encoded = QrCode::encodeText(view.pairUri)) {
            qr.emplace(std::move(encoded).value());
        }
        PaintState state;
        state.view              = view;
        state.qr                = qr ? &*qr : nullptr;
        state.dark              = resolveDark(theme);
        state.palette           = makePalette(state.dark);
        state.remaining         = view.remaining;
        state.pixelsPerDip      = scale;
        state.roundedBackground = true;
        target->BeginDraw();
        Painter(target.Get(), dwrite.Get(), styles, state).paint();
        if (FAILED(target->EndDraw())) {
            return fail("EndDraw");
        }

        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(file.wstring().c_str(), GENERIC_WRITE))
            || FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))
            || FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
            || FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))
            || FAILED(frame->WriteSource(bitmap.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
            return fail("PNG encoding");
        }
    }
    if (owned) {
        CoUninitialize();
    }
    return {};
}

} // namespace nl::ui

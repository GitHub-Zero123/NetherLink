#pragma once
#include <algorithm>
#include <string>
#include <string_view>

namespace apk {
    // The Android widgets index text by UTF-16 code units, not UTF-8 bytes.
    // These conversions are also used by the JNI string adapters.
    std::wstring utf16(std::string_view text);
    std::string  utf8(std::wstring_view text);

    class TextBox {
        static constexpr size_t capacity = 65536;
        std::wstring            value;
        size_t                  limit   = capacity, point{}, anchor{};
        bool                    numeric = false;
        wchar_t                 high{};
        static bool             lead(wchar_t ch) { return ch >= 0xd800 && ch <= 0xdbff; }
        static bool             trail(wchar_t ch) { return ch >= 0xdc00 && ch <= 0xdfff; }
        size_t                  before(size_t p) const {
            if (!p) return 0;
            return p >= 2 && trail(value[p - 1]) && lead(value[p - 2]) ? p - 2 : p - 1;
        }
        size_t after(size_t p) const {
            if (p >= value.size()) return value.size();
            return p + 1 < value.size() && lead(value[p]) && trail(value[p + 1]) ? p + 2 : p + 1;
        }
        void move(size_t to, bool select) {
            point = to;
            if (!select) anchor = point;
            high = 0;
        }

    public:
        bool                visible = false, multiline = false;
        const std::wstring& text() const { return value; }
        size_t              caret() const { return point; }
        void                setCaret(int position) {
            size_t p = std::clamp(position, 0, int(value.size()));
            if (p && p < value.size() && trail(value[p]) && lead(value[p - 1])) --p;
            move(p, false);
        }
        void set(std::wstring text) {
            if (text.size() > capacity) text.resize(capacity);
            if (!text.empty() && lead(text.back())) text.pop_back();
            value = std::move(text);
            move(value.size(), false);
        }
        void show(std::wstring text, int length, bool limited, bool digits, bool multi) {
            limit     = limited && length > 0 ? std::min(size_t(length), capacity) : capacity;
            visible   = true;
            numeric   = digits;
            multiline = multi;
            if (text.size() > limit) text.resize(limit);
            set(std::move(text));
        }
        void hide() {
            visible = false;
            high    = 0;
            anchor  = point;
        }
        void cancelComposition() { high = 0; }
        bool replace(std::wstring_view input) {
            auto [lo, hi]     = std::minmax(point, anchor);
            size_t       kept = value.size() - (hi - lo);
            std::wstring insert;
            for (size_t i = 0; i < input.size(); ++i) {
                auto c = input[i];
                if (numeric && (c < L'0' || c > L'9')) continue;
                if ((c < 32 && !(c == L'\n' && multiline)) || c == 127 || trail(c)) continue;
                if (lead(c) && (i + 1 == input.size() || !trail(input[i + 1]))) continue;
                if (kept + insert.size() + (lead(c) ? 2 : 1) > limit) break;
                insert += c;
                if (lead(c)) insert += input[++i];
            }
            if (insert.empty() && (!input.empty() || lo == hi)) return false;
            auto next = lo + insert.size();
            value.replace(lo, hi - lo, insert);
            move(next, false);
            return true;
        }
        bool character(wchar_t ch) {
            if (lead(ch)) {
                high = ch;
                return false;
            }
            wchar_t units[]{high, ch};
            high      = 0;
            bool pair = units[0] && trail(ch);
            return replace(std::wstring_view(units + (pair ? 0 : 1), pair ? 2 : 1));
        }
        // Returns true only when the client needs a new full-text notification.
        bool edit(int key, bool shift, bool ctrl, std::wstring& clipboard) {
            auto lo = std::min(point, anchor), hi = std::max(point, anchor);
            high = 0;
            if (ctrl) {
                if (key == 29) {
                    anchor = 0;
                    point  = value.size();
                    return false;
                } // A
                if (key == 50) return !clipboard.empty() && replace(clipboard); // V
                if ((key == 31 || key == 52) && hi != lo) {
                    clipboard = value.substr(lo, hi - lo);
                    if (key == 52) return replace({});
                }
                return false;
            }
            switch (key) {
            case 67:
                if (lo == hi) anchor = before(point);
                return replace({});
            case 112:
                if (lo == hi) anchor = after(point);
                return replace({});
            case 21:
                move(!shift && lo != hi ? lo : before(point), shift);
                break;
            case 22:
                move(!shift && lo != hi ? hi : after(point), shift);
                break;
            case 122:
                move(0, shift);
                break;
            case 123:
                move(value.size(), shift);
                break;
            }
            return false;
        }
    };
} // namespace apk

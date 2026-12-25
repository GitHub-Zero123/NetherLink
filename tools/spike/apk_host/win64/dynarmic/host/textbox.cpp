#include "textbox.hpp"
#include <windows.h>
#include <limits>
#include <stdexcept>
namespace apk {
    static_assert(sizeof(wchar_t) == 2);
    std::wstring utf16(std::string_view text) {
        if (text.empty()) return {};
        if (text.size() > INT_MAX) throw std::runtime_error("UTF-8 input too large");
        // The number of UTF-16 units never exceeds the number of input bytes.
        std::wstring result(text.size(), L'\0');
        auto n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()));
        if (!n) throw std::runtime_error("invalid UTF-8 conversion");
        result.resize(n);
        return result;
    }
    std::string utf8(std::wstring_view text) {
        if (text.empty()) return {};
        if (text.size() > INT_MAX / 3) throw std::runtime_error("UTF-16 input too large");
        std::string result(text.size() * 3, '\0');
        auto        n = WideCharToMultiByte(
            CP_UTF8,
            0,
            text.data(),
            int(text.size()),
            result.data(),
            int(result.size()),
            nullptr,
            nullptr
        );
        if (!n) throw std::runtime_error("invalid UTF-16 conversion");
        result.resize(n);
        return result;
    }
} // namespace apk

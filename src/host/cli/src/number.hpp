#pragma once

#include <charconv>
#include <cmath>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

namespace nl::cli {

// Older Apple libc++ versions have only the integral overload of from_chars.
// Match the CLI's dot decimal syntax regardless of the user's locale.
template <typename T>
bool parseNumber(const std::string_view text, T& value) {
    if (text.empty() || text.front() == '+') return false;
#ifndef _WIN32
    if constexpr (std::is_floating_point_v<T>) {
        std::istringstream input{std::string(text)};
        input.imbue(std::locale::classic());
        input >> std::noskipws >> value;
        return input && input.eof() && std::isfinite(value);
    } else
#endif
    {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size() && std::isfinite(value);
    }
}

} // namespace nl::cli

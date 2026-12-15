#include "netherlink/cli/app.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

namespace {

std::string toUtf8(const wchar_t* text) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(length - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
    return out;
}

std::optional<std::string> readEnvironment(const std::string_view name) {
    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
    std::wstring wideName(static_cast<std::size_t>(wideLength), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wideName.data(), wideLength);
    const DWORD size = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);
    if (size == 0) {
        return std::nullopt;
    }
    std::wstring value(size, L'\0');
    const DWORD  written = GetEnvironmentVariableW(wideName.c_str(), value.data(), size);
    value.resize(written);
    return toUtf8(value.c_str());
}

} // namespace

int wmain(const int argc, wchar_t* argv[]) {
    // 输出统一为 UTF-8：控制台按 UTF-8 显示，管道里也是 UTF-8 字节。
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int index = 1; index < argc; ++index) {
        args.push_back(toUtf8(argv[index]));
    }
    const nl::cli::Environment environment{readEnvironment};
    return nl::cli::run(args, std::cout, std::cerr, environment);
}

#else

int main(const int argc, char* argv[]) {
    std::vector<std::string> args(argv + 1, argv + argc);
    const nl::cli::Environment environment{[](const std::string_view name) -> std::optional<std::string> {
        const char* value = std::getenv(std::string(name).c_str());
        return value == nullptr ? std::nullopt : std::optional<std::string>(value);
    }};
    return nl::cli::run(args, std::cout, std::cerr, environment);
}

#endif

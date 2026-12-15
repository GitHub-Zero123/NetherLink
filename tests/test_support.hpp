#pragma once

// 极简测试支持：与 MCDevLink 的测试风格一致，不引入第三方测试框架。
#include <iostream>

namespace nl::test {

inline int& failures() {
    static int count = 0;
    return count;
}

inline void check(const bool condition, const char* expression, const char* file, const int line) {
    if (!condition) {
        std::cerr << file << ":" << line << ": check failed: " << expression << '\n';
        ++failures();
    }
}

inline int finish(const char* suite) {
    if (failures() == 0) {
        std::cout << suite << ": all checks passed\n";
        return 0;
    }
    std::cerr << suite << ": " << failures() << " check(s) failed\n";
    return 1;
}

} // namespace nl::test

#define CHECK(expression) ::nl::test::check(static_cast<bool>(expression), #expression, __FILE__, __LINE__)

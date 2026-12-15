# 用法：cmake -DINPUT=<file> -DOUTPUT=<cpp> -DSYMBOL=<name> -P EmbedText.cmake
# 以十六进制字节数组生成，不受原始字符串字面量长度和分隔符限制。
file(READ "${INPUT}" content HEX)
string(LENGTH "${content}" hexLength)
math(EXPR byteCount "${hexLength} / 2")

# CMake 正则不支持 {n} 量词，所以不做分行；单行字节数组对编译器没有影响。
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${content}")

file(WRITE "${OUTPUT}"
"// Generated from ${INPUT}. Do not edit.
#include <cstddef>
#include <string_view>

namespace {
constexpr unsigned char kData[] = {
    ${bytes} 0x00
};
} // namespace

namespace nl::embedded {
std::string_view ${SYMBOL}() noexcept {
    return std::string_view(reinterpret_cast<const char*>(kData), ${byteCount});
}
} // namespace nl::embedded
")

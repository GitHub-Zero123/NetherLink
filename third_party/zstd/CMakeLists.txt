# zstd 1.5.7（https://github.com/facebook/zstd ，BSD 许可证，见同目录 LICENSE）。
# 只取官方发布包 zstd-1.5.7.tar.gz（SHA-256 eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3）
# 中 lib/ 下的 common、compress、decompress 与公开头文件；不含字典训练、旧格式与多线程压缩。
# 用途：Mod 上传流的压缩（PC 的 daemon 压缩，手机的 agent 解压），见 docs/design.md §10。
enable_language(C)

file(GLOB NETHERLINK_ZSTD_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/lib/common/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/lib/compress/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/lib/decompress/*.c"
)
add_library(netherlink_zstd STATIC ${NETHERLINK_ZSTD_SOURCES})
add_library(NetherLink::zstd ALIAS netherlink_zstd)
target_include_directories(netherlink_zstd SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lib")
# 不用汇编版 Huffman 解码（只有 x86_64 的 .S，且 MSVC 不支持）；单线程
target_compile_definitions(netherlink_zstd PRIVATE ZSTD_DISABLE_ASM)
# Debug 构建也优化 zstd 本身：-O0 下压缩与解压慢一个数量级（MSVC 的 /O2 与 Debug 的 /RTC1 冲突，保持默认）
if(NOT MSVC)
    target_compile_options(netherlink_zstd PRIVATE -O2)
endif()
set_target_properties(netherlink_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)

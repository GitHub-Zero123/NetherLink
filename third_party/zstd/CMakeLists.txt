# zstd 1.5.7（https://github.com/facebook/zstd ，BSD 许可证，见同目录 LICENSE）。
# 只取官方发布包 zstd-1.5.7.tar.gz（SHA-256 eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3）
# 中 lib/ 下的 common、compress、decompress 与公开头文件；不含字典训练、旧格式与多线程压缩。
# 用途：Mod 上传流的压缩（PC 的 daemon 压缩，手机的 agent 解压），见 docs/design.md §10。
enable_language(C)

# 只编译调用方需要的方向；主机端同步测试同时链接两端，共用熵编码和校验实现。
add_library(netherlink_zstd_common STATIC EXCLUDE_FROM_ALL
    lib/common/entropy_common.c
    lib/common/error_private.c
    lib/common/fse_decompress.c
    lib/common/xxhash.c
    lib/common/zstd_common.c
)
target_include_directories(netherlink_zstd_common SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lib")

add_library(netherlink_zstd_encoder STATIC EXCLUDE_FROM_ALL
    lib/compress/fse_compress.c
    lib/compress/hist.c
    lib/compress/huf_compress.c
    lib/compress/zstd_compress.c
    lib/compress/zstd_compress_literals.c
    lib/compress/zstd_compress_sequences.c
    lib/compress/zstd_compress_superblock.c
    lib/compress/zstd_double_fast.c
    lib/compress/zstd_fast.c
    lib/compress/zstd_ldm.c
    lib/compress/zstd_preSplit.c
)
add_library(NetherLink::zstd_encoder ALIAS netherlink_zstd_encoder)
target_link_libraries(netherlink_zstd_encoder PUBLIC netherlink_zstd_common)
# daemon.cpp 的 kZstdLevel 固定为 3。1.5.7 的 clevels.h 在所有输入长度下均选 dfast。
target_compile_definitions(netherlink_zstd_encoder PRIVATE
    ZSTD_EXCLUDE_GREEDY_BLOCK_COMPRESSOR
    ZSTD_EXCLUDE_LAZY_BLOCK_COMPRESSOR
    ZSTD_EXCLUDE_LAZY2_BLOCK_COMPRESSOR
    ZSTD_EXCLUDE_BTLAZY2_BLOCK_COMPRESSOR
    ZSTD_EXCLUDE_BTOPT_BLOCK_COMPRESSOR
    ZSTD_EXCLUDE_BTULTRA_BLOCK_COMPRESSOR
)

add_library(netherlink_zstd_decoder STATIC EXCLUDE_FROM_ALL
    lib/decompress/huf_decompress.c
    lib/decompress/zstd_ddict.c
    lib/decompress/zstd_decompress.c
    lib/decompress/zstd_decompress_block.c
)
add_library(NetherLink::zstd_decoder ALIAS netherlink_zstd_decoder)
target_link_libraries(netherlink_zstd_decoder PUBLIC netherlink_zstd_common)

foreach(target IN ITEMS netherlink_zstd_common netherlink_zstd_encoder netherlink_zstd_decoder)
    target_compile_definitions(${target} PRIVATE ZSTD_DISABLE_ASM)
    set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # Windows Release 保持 C 编译器的 /O2，只有 C++ 按体积优化。
    if(NOT MSVC)
        target_compile_options(${target} PRIVATE -O2)
    endif()
endforeach()

include_guard(GLOBAL)

# 为 NetherLink 自有 target 设置统一的语言标准与警告级别。
# 第三方 target（MCDevLink 等）不经过这里，保持各自的设置。
function(netherlink_target_defaults target)
    target_compile_features(${target} PUBLIC cxx_std_20)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)

    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc /Zc:__cplusplus)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        if(NETHERLINK_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(NETHERLINK_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# Android 共享库公共链接设置：屏蔽静态库（libc++_static/MCDevLink/zstd）符号导出，仅保留显式 JNIEXPORT 入口，
# 并在非 Debug 构建中启用未引用段回收与安全相同代码折叠。
function(netherlink_android_shared_defaults target)
    if(ANDROID)
        target_link_options(
            ${target}
            PRIVATE
                "-Wl,--exclude-libs,ALL"
                "$<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections>"
                "$<$<NOT:$<CONFIG:Debug>>:-Wl,--icf=safe>"
        )
    endif()
endfunction()

# 内嵌文本资源：把文件内容生成为 `std::string_view <symbol>()`，修改源文件后自动重新生成。
function(netherlink_embed_text target symbol source)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/embedded/${symbol}.cpp")
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -DINPUT=${source} -DOUTPUT=${output} -DSYMBOL=${symbol}
                -P "${PROJECT_SOURCE_DIR}/cmake/EmbedText.cmake"
        DEPENDS "${source}" "${PROJECT_SOURCE_DIR}/cmake/EmbedText.cmake"
        COMMENT "Embedding ${source}"
        VERBATIM
    )
    target_sources(${target} PRIVATE "${output}")
endfunction()

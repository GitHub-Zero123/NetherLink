# Release 构建后裁剪 macOS 可执行文件的符号表，并重新 ad-hoc 签名：
# 1. 输出到新文件再原子替换，避免 Apple Silicon 内核缓存旧 inode 的签名导致执行被 SIGKILL；
# 2. 仅在 Release 配置下生效，Debug 构建保留完整符号。
if(NOT DEFINED BINARY OR "${BINARY}" STREQUAL "")
    message(FATAL_ERROR "StripAppleBinary.cmake requires -DBINARY=<path>")
endif()

if(NOT CONFIG STREQUAL "Release")
    return()
endif()

find_program(APPLE_STRIP strip REQUIRED)
find_program(APPLE_CODESIGN codesign REQUIRED)

set(tmp "${BINARY}.stripped")
file(REMOVE "${tmp}")

execute_process(
    COMMAND "${APPLE_STRIP}" -o "${tmp}" "${BINARY}"
    RESULT_VARIABLE strip_rc
)
if(NOT strip_rc EQUAL 0)
    file(REMOVE "${tmp}")
    message(FATAL_ERROR "strip failed on ${BINARY} (exit code ${strip_rc})")
endif()

execute_process(
    COMMAND "${APPLE_CODESIGN}" --force --sign - "${tmp}"
    RESULT_VARIABLE sign_rc
)
if(NOT sign_rc EQUAL 0)
    file(REMOVE "${tmp}")
    message(FATAL_ERROR "codesign failed on ${tmp} (exit code ${sign_rc})")
endif()

file(RENAME "${tmp}" "${BINARY}")

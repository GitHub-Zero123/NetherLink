cmake_minimum_required(VERSION 3.24)

project(
    NetherLink
    VERSION 0.1.2
    DESCRIPTION "PC-driven bridge for automated testing of Minecraft mods on Android"
    LANGUAGES CXX
)

option(NETHERLINK_BUILD_TESTS "Build NetherLink unit tests" ${PROJECT_IS_TOP_LEVEL})
option(NETHERLINK_BUILD_GUI "Build the desktop workbench (Windows and macOS)" OFF)
option(NETHERLINK_BUILD_SPIKES "Build M0 spike tools" ${PROJECT_IS_TOP_LEVEL})
option(NETHERLINK_BUILD_DEV_TOOLS "Build tools for developing NetherLink itself" ${PROJECT_IS_TOP_LEVEL})
option(NETHERLINK_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in NetherLink targets" OFF)

# 与 MCDevTool 一致：顶层构建时使用静态 CRT。MCDevLink 不设置 CRT，会继承这里的选择。
if(PROJECT_IS_TOP_LEVEL AND MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(APPLE)
    # std::stop_token and std::jthread are still behind this flag in Apple's libc++.
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fexperimental-library>")
    add_link_options(-fexperimental-library)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(NetherLinkTarget)

# 网页后台：只构建浏览器里的工作台（docs/server.md），命令由服务器上的 nlk 执行。
if(EMSCRIPTEN)
    add_subdirectory(src/host/web)
    return()
endif()

# 运行侧：PC 构建 daemon 与 CLI；Android 构建 agent。两端都构建 common/proto/link。
if(ANDROID)
    set(NETHERLINK_SIDE "agent")
    # 默认隐藏所有非 JNI 符号（覆盖自研库、MCDevLink 与 zstd），避免模板长符号名膨胀 .dynsym/.dynstr。
    set(CMAKE_C_VISIBILITY_PRESET hidden)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
else()
    set(NETHERLINK_SIDE "host")
endif()
message(STATUS "NetherLink side: ${NETHERLINK_SIDE}")

# MCDevLink（Safaia）只由 agent 与 spike 工具使用；EXCLUDE_FROM_ALL 保证没人链接时不参与构建。
add_subdirectory(external/MCDevLink EXCLUDE_FROM_ALL)

# asio 与 nlohmann/json 与 MCDevLink 使用同一份，避免两个版本并存。
set(NETHERLINK_MCDEVLINK_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/external/MCDevLink/third_party")

add_library(netherlink_json INTERFACE)
add_library(NetherLink::json ALIAS netherlink_json)
target_include_directories(
    netherlink_json SYSTEM INTERFACE "${NETHERLINK_MCDEVLINK_THIRD_PARTY}/nlohmann/include"
)

add_library(netherlink_asio INTERFACE)
add_library(NetherLink::asio ALIAS netherlink_asio)
target_include_directories(netherlink_asio SYSTEM INTERFACE "${NETHERLINK_MCDEVLINK_THIRD_PARTY}/asio/include")
target_compile_definitions(netherlink_asio INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
if(WIN32)
    target_compile_definitions(netherlink_asio INTERFACE _WIN32_WINNT=0x0A00)
    target_link_libraries(netherlink_asio INTERFACE ws2_32 mswsock)
endif()

# zstd：Mod 上传流的压缩（两端各用一份同版本的源码）
add_subdirectory(third_party/zstd)

add_subdirectory(src/common)
add_subdirectory(src/proto)
add_subdirectory(src/link)
# 只在 Android 目标或主机端测试依赖它时才构建，不让纯 CLI 构建带上游戏运行时。
add_subdirectory(src/agent/core EXCLUDE_FROM_ALL)

if(NETHERLINK_SIDE STREQUAL "host")
    find_package(Threads REQUIRED)
    target_link_libraries(netherlink_asio INTERFACE Threads::Threads)
    add_subdirectory(src/host/core)
    add_subdirectory(src/host/ui)
    add_subdirectory(src/host/cli)
    if(NETHERLINK_BUILD_GUI)
        if(NOT WIN32 AND NOT APPLE)
            message(FATAL_ERROR "The NetherLink desktop workbench supports Windows and macOS")
        endif()
        add_subdirectory(src/host/gui)
    endif()
else()
    add_subdirectory(src/agent)
    add_subdirectory(src/game_bridge)
endif()

if(NETHERLINK_BUILD_SPIKES)
    add_subdirectory(tools/spike)
endif()

if(NETHERLINK_BUILD_DEV_TOOLS AND NETHERLINK_SIDE STREQUAL "host")
    add_subdirectory(tools/dev)
endif()

if(NETHERLINK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

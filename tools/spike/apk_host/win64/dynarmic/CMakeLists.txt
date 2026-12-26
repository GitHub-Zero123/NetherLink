cmake_minimum_required(VERSION 3.24)
project(nl_guest_dynarmic LANGUAGES C CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8
   OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    message(FATAL_ERROR "Only Windows x64 (MSVC) is supported by this backend")
endif()

set(DYNARMIC_DIR "" CACHE PATH "h-sumiya/dynarmic checkout; see apk_host/README.md")
if(NOT EXISTS "${DYNARMIC_DIR}/src/dynarmic/interface/A64/shared_code_cache.h")
    message(FATAL_ERROR "Set DYNARMIC_DIR to the pinned Dynarmic checkout")
endif()

# One guest ISA and one host backend. No A32, test fixtures, LLVM or shared dependency DLLs.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(BUILD_SHARED_LIBS OFF)
set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_FRONTENDS "A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_LLVM OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(CMAKE_POLICY_DEFAULT_CMP0167 OLD)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(Boost_NO_BOOST_CMAKE ON)
add_subdirectory("${DYNARMIC_DIR}" dyn EXCLUDE_FROM_ALL)
# The common IR printer requires a32_types.cpp for register names even
# without an A32 decoder. Reject any extra architecture-specific sources.
get_target_property(dyn_sources dynarmic SOURCES)
foreach(src IN LISTS dyn_sources)
    if(src MATCHES "(^|/)frontend/A32/.*[.]cpp$" AND NOT src MATCHES "/a32_types[.]cpp$")
        message(FATAL_ERROR "Unexpected A32 frontend: ${src}")
    endif()
    if(src MATCHES "(^|/)backend/(arm64|riscv|arm32)/|backend/x64/a32_.*[.]cpp$")
        message(FATAL_ERROR "Unexpected CPU backend: ${src}")
    endif()
endforeach()
get_directory_property(host_arch DIRECTORY "${DYNARMIC_DIR}" DEFINITION ARCHITECTURE)
if(NOT host_arch STREQUAL "x86_64")
    message(FATAL_ERROR "Unexpected Dynarmic backend: ${host_arch}")
endif()

option(NL_BASELINE_PAGES "Inline checked RW page accesses in the x64 baseline emitter" ON)
if(NL_BASELINE_PAGES)
    include(baseline.cmake)
endif()

option(NL_COUNTED_TRACES "Fuse forward A64 branches with precise exit budgets" ON)
if(NL_COUNTED_TRACES)
    include(traces.cmake)
endif()

add_library(nl_guest_dynarmic SHARED cpu.cpp)
if(NL_COUNTED_TRACES)
    target_compile_definitions(nl_guest_dynarmic PRIVATE NL_COUNTED_TRACES)
    target_include_directories(nl_guest_dynarmic BEFORE PRIVATE "${overlay}")
    set_property(SOURCE cpu.cpp APPEND PROPERTY OBJECT_DEPENDS "${overlay}/dynarmic/backend/x64/a64_shared_code_cache.h")
endif()
target_compile_features(nl_guest_dynarmic PRIVATE cxx_std_20)
target_link_libraries(nl_guest_dynarmic PRIVATE dynarmic)
target_compile_options(nl_guest_dynarmic PRIVATE /W4 /EHsc)
target_link_options(nl_guest_dynarmic PRIVATE /OPT:REF /OPT:ICF)

# Independent console program, without a host scripting interpreter.
get_filename_component(REPO "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
add_library(apk_inflate STATIC host/apk_inflate.c)
target_include_directories(apk_inflate PRIVATE "${REPO}/third_party/freetype/src/gzip")
target_compile_features(apk_inflate PRIVATE c_std_11)
add_library(apk_files STATIC host/apk.cpp host/memory.cpp host/program_cache.cpp)
target_compile_features(apk_files PUBLIC cxx_std_20)
target_compile_options(apk_files PRIVATE /W4 /EHsc)
target_link_libraries(apk_files PRIVATE apk_inflate)

add_executable(nl_apk_host host/main.cpp host/elf.cpp host/runtime.cpp host/guest_worker.cpp host/jni.cpp
    host/storage.cpp host/libc.cpp host/platform.cpp host/graphics.cpp host/window.cpp host/input.cpp host/textbox.cpp)
target_compile_features(nl_apk_host PRIVATE cxx_std_20)
target_compile_options(nl_apk_host PRIVATE /W4 /EHsc /utf-8)
target_compile_definitions(nl_apk_host PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(nl_apk_host PRIVATE nl_guest_dynarmic apk_files bcrypt crypt32 ws2_32 user32 advapi32 dwmapi imm32)
target_link_options(nl_apk_host PRIVATE /OPT:REF /OPT:ICF)
target_include_directories(nl_apk_host SYSTEM PRIVATE "${REPO}/third_party/SDL/src/video/khronos")
set(launcher "${REPO}/android/app/src/main/resources/netherlink/nl_start_world.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${launcher}")
file(READ "${launcher}" GUEST_SCRIPT)
configure_file(host/launch.hpp.in launch.hpp @ONLY)
target_sources(nl_apk_host PRIVATE host/offline.cpp)
target_include_directories(nl_apk_host PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(nl_apk_host SYSTEM PRIVATE "${REPO}/external/MCDevLink/third_party/nlohmann/include")

enable_testing()
add_executable(nl_apk_host_tests host/test.cpp host/window.cpp host/textbox.cpp)
target_compile_definitions(nl_apk_host_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(nl_apk_host_tests PRIVATE /W4 /EHsc)
target_link_libraries(nl_apk_host_tests PRIVATE apk_files user32 advapi32 dwmapi imm32)
add_test(NAME apk_files COMMAND nl_apk_host_tests)
add_executable(nl_cpu_tests host/cpu_test.cpp host/guest_worker.cpp)
target_compile_definitions(nl_cpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_features(nl_cpu_tests PRIVATE cxx_std_20)
target_compile_options(nl_cpu_tests PRIVATE /W4 /EHsc)
target_link_libraries(nl_cpu_tests PRIVATE nl_guest_dynarmic)
if(NL_COUNTED_TRACES)
    target_compile_definitions(nl_cpu_tests PRIVATE NL_COUNTED_TRACES)
endif()
add_test(NAME apk_cpu COMMAND nl_cpu_tests)
set_property(SOURCE host/cpu_test.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/atomic_add.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/atomic_cas.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/guest_worker.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/game_clock.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/hotspots.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/trace_profile.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/guest_mutex.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/ndk_mutex.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu_api.hpp" "${CMAKE_CURRENT_SOURCE_DIR}/host/timing.hpp")

# On localized MSVC installs Ninja can miss /showIncludes lines if the developer
# shell and CMake use different code pages. Never mix different Host layouts.
get_target_property(host_sources nl_apk_host SOURCES)
set_property(SOURCE ${host_sources} APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/host/game_clock.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/hotspots.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/trace_profile.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/guest_mutex.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/ndk_mutex.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/runtime.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/guest_worker.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/mappings.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/window.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/input.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/presentation.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/graphics.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/timing.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu_api.hpp")
set_property(SOURCE ${host_sources} host/apk.cpp host/memory.cpp host/test.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/host/apk.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/storage.hpp")
set_property(SOURCE ${host_sources} host/test.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/host/textbox.hpp")
set_property(SOURCE host/program_cache.cpp host/graphics.cpp host/test.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/host/program_cache.hpp" "${CMAKE_CURRENT_SOURCE_DIR}/host/apk.hpp")
set_property(SOURCE host/main.cpp host/test.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/host/silent_packs.hpp")
set_property(SOURCE host/test.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/host/trace_profile.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu_api.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/mappings.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/window.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/input.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/presentation.hpp")
set_property(SOURCE ${host_sources} cpu.cpp host/cpu_test.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/thread_queries.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../guest_ops.hpp")
set_property(SOURCE cpu.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cpu_api.hpp")
set_property(SOURCE host/offline.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/launch.hpp")

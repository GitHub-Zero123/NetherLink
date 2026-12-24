cmake_minimum_required(VERSION 3.24)
project(nl_guest_libc LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "This probe requires MSVC x64")
endif()
set(UNICORN_DIR "" CACHE PATH "Unicorn 2.1.4 Python package directory")
if(NOT EXISTS "${UNICORN_DIR}/include/unicorn/unicorn.h")
    message(FATAL_ERROR "Set UNICORN_DIR to the directory containing unicorn/__init__.py")
endif()

add_library(nl_guest_libc SHARED guest_libc.cpp)
target_compile_features(nl_guest_libc PRIVATE cxx_std_17)
target_include_directories(nl_guest_libc SYSTEM PRIVATE "${UNICORN_DIR}/include")
# The wheel's unicorn.lib is a full static engine, not the DLL import library.
# Link explicitly to the same unicorn.dll already used by the Python host.
set(IMPORT_LIB "${CMAKE_CURRENT_BINARY_DIR}/unicorn_import.lib")
add_custom_command(OUTPUT "${IMPORT_LIB}"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_CURRENT_SOURCE_DIR}/unicorn.def" "/out:${IMPORT_LIB}"
    DEPENDS unicorn.def VERBATIM)
add_custom_target(nl_unicorn_import DEPENDS "${IMPORT_LIB}")
add_dependencies(nl_guest_libc nl_unicorn_import)
set_property(TARGET nl_guest_libc PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(nl_guest_libc PRIVATE "${IMPORT_LIB}")

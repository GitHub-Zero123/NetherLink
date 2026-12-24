include(FetchContent)
enable_language(C)
set(BUILD_SHARED_LIBS OFF)
set(FT_DISABLE_ZLIB ON)
set(FT_DISABLE_BZIP2 ON)
set(FT_DISABLE_PNG ON)
set(FT_DISABLE_HARFBUZZ ON)
set(FT_DISABLE_BROTLI ON)
FetchContent_Declare(freetype
    URL https://codeload.github.com/freetype/freetype/tar.gz/refs/tags/VER-2-14-1
    URL_HASH SHA256=44bd69d1f0750603410cfd4f26f1c5523c5a3a087a2dfa8639b757dc7c6677be
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE OVERRIDE_FIND_PACKAGE)
FetchContent_MakeAvailable(freetype)
if(MSVC)
    target_compile_options(freetype PRIVATE /utf-8)
endif()
if(NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
FetchContent_Declare(rmlui
    URL https://codeload.github.com/mikke89/RmlUi/tar.gz/refs/tags/6.3
    URL_HASH SHA256=d977298bb6147610e5984d5db85ddf284020d655a8713913f6982074f1dbdede
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(rmlui)

# RmlUi ships the Vulkan loader, allocator and compiled SPIR-V with this backend.
set(backends "${rmlui_SOURCE_DIR}/Backends")
include(Renderer.cmake)
add_library(nl_gui_backend STATIC "${backends}/RmlUi_Platform_Win32.cpp" "${CMAKE_CURRENT_BINARY_DIR}/renderer.cpp")
target_include_directories(nl_gui_backend SYSTEM PUBLIC "${backends}")
target_include_directories(nl_gui_backend PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(nl_gui_backend PUBLIC RmlUi::Core imm32)

add_library(nl_gui_model STATIC workspace.cpp task.cpp)
netherlink_target_defaults(nl_gui_model)
target_include_directories(nl_gui_model PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(nl_gui_model PUBLIC NetherLink::host_core)

add_library(nl_gui_bridge STATIC bridge.cpp preview.cpp)
netherlink_target_defaults(nl_gui_bridge)
target_link_libraries(nl_gui_bridge PUBLIC nl_gui_model PRIVATE NetherLink::cli windowscodecs ole32)

enable_language(RC)
add_executable(nlk_gui WIN32 main.cpp desktop.cpp menus.cpp virtual_list.cpp desktop.rc)
set_source_files_properties(desktop.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/desktop.ico"
    COMPILE_DEFINITIONS "NLK_MAJOR=${PROJECT_VERSION_MAJOR};NLK_MINOR=${PROJECT_VERSION_MINOR};NLK_PATCH=${PROJECT_VERSION_PATCH}")
netherlink_target_defaults(nlk_gui)
netherlink_embed_text(nlk_gui desktopMarkup "${CMAKE_CURRENT_SOURCE_DIR}/desktop.rml")
netherlink_embed_text(nlk_gui desktopIcons "${CMAKE_CURRENT_SOURCE_DIR}/icons.png")
target_link_libraries(nlk_gui PRIVATE nl_gui_backend nl_gui_bridge dwmapi ole32 shell32)
target_compile_definitions(nlk_gui PRIVATE RMLUI_DISABLE_INCLUDE_WINDOWS UNICODE _UNICODE)
set_target_properties(nlk_gui PROPERTIES OUTPUT_NAME nlk-gui RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/host/cli")
add_dependencies(nlk_gui nlk)

# Explicit desktop-only staging; never bundle a local APK or the developer's NLK_HOME.
install(TARGETS nlk nlk_gui RUNTIME DESTINATION . COMPONENT desktop)
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
    "${PROJECT_SOURCE_DIR}/docs/agents.md" "${PROJECT_SOURCE_DIR}/docs/automation.md"
    DESTINATION . COMPONENT desktop)
function(desktop_license name path)
    install(FILES "${path}" DESTINATION licenses RENAME "${name}.txt" COMPONENT desktop)
endfunction()
desktop_license(RmlUi "${rmlui_SOURCE_DIR}/LICENSE.txt")
desktop_license(RmlUi-containers "${rmlui_SOURCE_DIR}/Include/RmlUi/Core/Containers/LICENSE.txt")
desktop_license(VulkanMemoryAllocator "${backends}/RmlUi_Vulkan/LICENSE.txt")
desktop_license(FreeType "${freetype_SOURCE_DIR}/docs/FTL.TXT")
desktop_license(zstd "${PROJECT_SOURCE_DIR}/third_party/zstd/LICENSE")
desktop_license(asio "${NETHERLINK_MCDEVLINK_THIRD_PARTY}/asio/LICENSE_1_0.txt")
desktop_license(nlohmann-json "${NETHERLINK_MCDEVLINK_THIRD_PARTY}/nlohmann/LICENSE.MIT")

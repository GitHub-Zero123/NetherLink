# The desktop workbench compiled to WebAssembly. The pages are the ones in src/host/gui; only the
# window host, the bridge to nlk and the image decoder differ.
#   emcmake cmake -S . -B build/web -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/web
set(third_party "${PROJECT_SOURCE_DIR}/third_party")
set(gui "${PROJECT_SOURCE_DIR}/src/host/gui")
foreach(name freetype RmlUi)
    if(NOT EXISTS "${third_party}/${name}/CMakeLists.txt")
        message(FATAL_ERROR "third_party/${name} is empty. Run: git submodule update --init --depth 1 third_party/${name}")
    endif()
endforeach()

# Pages report bad input by throwing, so everything is built with native WebAssembly exceptions.
add_compile_options(-fwasm-exceptions -sSUPPORT_LONGJMP=wasm)
add_link_options(-fwasm-exceptions -sSUPPORT_LONGJMP=wasm)

enable_language(C)
set(BUILD_SHARED_LIBS OFF)
foreach(feature ZLIB BZIP2 PNG HARFBUZZ BROTLI)
    set(FT_DISABLE_${feature} ON)
endforeach()
add_subdirectory("${third_party}/freetype" "${CMAKE_BINARY_DIR}/third_party/freetype" EXCLUDE_FROM_ALL)
if(NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
set(CMAKE_DISABLE_FIND_PACKAGE_Freetype ON)
add_subdirectory("${third_party}/RmlUi" "${CMAKE_BINARY_DIR}/third_party/RmlUi" EXCLUDE_FROM_ALL)

add_subdirectory("${PROJECT_SOURCE_DIR}/src/common" "${CMAKE_BINARY_DIR}/src/common" EXCLUDE_FROM_ALL)

add_executable(nlk_web
    main.cpp
    bridge.cpp
    "${gui}/desktop.cpp" "${gui}/menus.cpp" "${gui}/virtual_list.cpp" "${gui}/inspector.cpp" "${gui}/perf.cpp"
    "${gui}/workspace.cpp" "${gui}/task.cpp" "${gui}/log_text.cpp" "${gui}/ui_tree.cpp"
    "${PROJECT_SOURCE_DIR}/src/host/core/src/mcdev_project.cpp"
    "${third_party}/RmlUi/Backends/RmlUi_Renderer_GL3.cpp"
)
netherlink_target_defaults(nlk_web)
netherlink_embed_text(nlk_web desktopMarkup "${gui}/desktop.rml")
target_compile_definitions(nlk_web PRIVATE RMLUI_NUM_MSAA_SAMPLES=4)
target_include_directories(nlk_web PRIVATE "${gui}" "${PROJECT_SOURCE_DIR}/src/host/core/include")
target_include_directories(nlk_web SYSTEM PRIVATE
    "${third_party}/RmlUi/Backends" "${PROJECT_SOURCE_DIR}/external/MCDevLink/third_party/nlohmann/include")
target_link_libraries(nlk_web PRIVATE NetherLink::common RmlUi::Core)
target_link_options(nlk_web PRIVATE
    --no-entry
    -sMODULARIZE -sEXPORT_ES6 -sENVIRONMENT=web -sDYNAMIC_EXECUTION=0
    -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2
    -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=1MB
    -sEXPORTED_FUNCTIONS=_malloc,_free
    -sEXPORTED_RUNTIME_METHODS=HEAPU8,stringToNewUTF8,UTF8ToString
)
# The served directory: static page files, the module and the icons.
set(site "${CMAKE_BINARY_DIR}/site")
set_target_properties(nlk_web PROPERTIES OUTPUT_NAME workbench SUFFIX .js RUNTIME_OUTPUT_DIRECTORY "${site}")
file(GLOB pages CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/www/*")
add_custom_target(nlk_web_site ALL
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${pages} "${gui}/icons.png" "${site}"
    DEPENDS nlk_web VERBATIM)

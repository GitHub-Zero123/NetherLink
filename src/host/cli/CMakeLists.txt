add_library(nl_cli STATIC
    src/args.cpp
    src/automation.cpp
    src/commands.cpp
    src/exit_codes.cpp
    src/log_output.cpp
    src/output.cpp
    src/profile.cpp
    src/app.cpp
    src/daemon_client.cpp
    src/session_commands.cpp
)
add_library(NetherLink::cli ALIAS nl_cli)
netherlink_target_defaults(nl_cli)
target_include_directories(nl_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(nl_cli PUBLIC NetherLink::common NetherLink::proto NetherLink::link NetherLink::json NetherLink::host_core)
# Windows 用配对窗口，其他平台由前台 CLI 绘制终端二维码。
target_link_libraries(nl_cli PRIVATE NetherLink::host_ui)
target_compile_definitions(
    nl_cli
    PRIVATE
        NETHERLINK_VERSION="${PROJECT_VERSION}"
        NETHERLINK_COMPILER="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
        NETHERLINK_BUILD_TYPE="$<CONFIG>"
)
netherlink_embed_text(nl_cli agentGuide "${PROJECT_SOURCE_DIR}/docs/agents.md")

add_executable(nlk src/main.cpp)
netherlink_target_defaults(nlk)
target_link_libraries(nlk PRIVATE NetherLink::cli)
if(MSVC)
    target_link_options(nlk PRIVATE "$<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>")
elseif(APPLE)
    target_link_options(nlk PRIVATE "$<$<CONFIG:Release>:-Wl,-dead_strip>")
    add_custom_command(
        TARGET nlk POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
            "-DBINARY=$<TARGET_FILE:nlk>"
            "-DCONFIG=$<CONFIG>"
            -P "${PROJECT_SOURCE_DIR}/cmake/StripAppleBinary.cmake"
        COMMENT "Stripping and re-signing macOS nlk (Release)"
        VERBATIM
    )
endif()

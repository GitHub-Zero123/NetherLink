add_library(nl_cli STATIC
    src/args.cpp
    src/commands.cpp
    src/exit_codes.cpp
    src/output.cpp
    src/app.cpp
)
add_library(NetherLink::cli ALIAS nl_cli)
netherlink_target_defaults(nl_cli)
target_include_directories(nl_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(nl_cli PUBLIC NetherLink::common NetherLink::proto NetherLink::link NetherLink::json)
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

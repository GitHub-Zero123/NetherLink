function(netherlink_add_test name)
    add_executable(${name} ${ARGN})
    netherlink_target_defaults(${name})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME netherlink.${name} COMMAND ${name})
endfunction()

netherlink_add_test(common_tests common_tests.cpp)
target_link_libraries(common_tests PRIVATE NetherLink::common)

netherlink_add_test(proto_tests proto_tests.cpp)
target_link_libraries(proto_tests PRIVATE NetherLink::proto)

netherlink_add_test(link_tests link_tests.cpp)
target_link_libraries(link_tests PRIVATE NetherLink::link)

if(TARGET nl_host_core)
    netherlink_add_test(link_session_tests link_session_tests.cpp)
    target_link_libraries(link_session_tests PRIVATE NetherLink::host_core NetherLink::agent_core)
    netherlink_add_test(daemon_tests daemon_tests.cpp)
    target_link_libraries(daemon_tests PRIVATE NetherLink::host_core NetherLink::agent_core)
    netherlink_add_test(adb_tests adb_tests.cpp)
    target_link_libraries(adb_tests PRIVATE NetherLink::host_core)
    netherlink_add_test(mcdev_project_tests mcdev_project_tests.cpp)
    target_link_libraries(mcdev_project_tests PRIVATE NetherLink::host_core)
    netherlink_add_test(mod_sync_tests mod_sync_tests.cpp)
    target_link_libraries(mod_sync_tests PRIVATE NetherLink::host_core NetherLink::agent_core)
endif()

if(TARGET nl_cli)
    netherlink_add_test(cli_tests cli_tests.cpp)
    target_link_libraries(cli_tests PRIVATE NetherLink::cli)
endif()

netherlink_add_test(runtime_hub_tests runtime_hub_tests.cpp)
target_link_libraries(runtime_hub_tests PRIVATE NetherLink::agent_core)

if(TARGET nl_host_ui)
    netherlink_add_test(qr_tests qr_tests.cpp)
    target_link_libraries(qr_tests PRIVATE NetherLink::host_ui)
endif()

netherlink_add_test(game_session_tests game_session_tests.cpp)
target_link_libraries(game_session_tests PRIVATE NetherLink::agent_core)

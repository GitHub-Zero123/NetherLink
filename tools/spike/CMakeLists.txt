# M0 验证工具：不属于产品，只用于回答 docs/design.md §12 的问题。
add_executable(nl_spike_safaia_capture safaia_capture/main.cpp)
netherlink_target_defaults(nl_spike_safaia_capture)
target_link_libraries(nl_spike_safaia_capture PRIVATE MCDevLink::MCDevLink NetherLink::common NetherLink::json)

add_executable(nl_spike_runtime_server runtime_server/main.cpp)
netherlink_target_defaults(nl_spike_runtime_server)
target_link_libraries(nl_spike_runtime_server PRIVATE NetherLink::proto NetherLink::asio)

if(WIN32)
    add_executable(nl_spike_world_store EXCLUDE_FROM_ALL apk_host/win64/world_store.cpp)
    netherlink_target_defaults(nl_spike_world_store)
    target_link_libraries(nl_spike_world_store PRIVATE NetherLink::agent_core)
endif()

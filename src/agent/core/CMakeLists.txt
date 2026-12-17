# nl_agent_core：agent 中与平台无关的部分（asio + nl_proto），PC 与 Android 都构建，
# 以便在 Windows 上做单元测试。JNI 与 Android 生命周期在 src/agent 中。
add_library(nl_agent_core STATIC
    src/runtime_hub.cpp
    src/pc_link.cpp
    src/game_methods.cpp
    src/safaia_bridge.cpp
    src/mod_store.cpp
    src/game_session.cpp
)
add_library(NetherLink::agent_core ALIAS nl_agent_core)
netherlink_target_defaults(nl_agent_core)
target_include_directories(nl_agent_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nl_agent_core PUBLIC NetherLink::common NetherLink::proto NetherLink::link NetherLink::json NetherLink::asio)
# Safaia（MCDevLink）只在 safaia_bridge.cpp 内部使用，不暴露给链接方
target_link_libraries(nl_agent_core PRIVATE MCDevLink::MCDevLink NetherLink::zstd_decoder)

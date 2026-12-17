# nl_host_core：PC 侧与 CLI 无关的部分（设备接入点等），由 nlk daemon 与开发工具使用。
add_library(nl_host_core STATIC
    src/control.cpp
    src/daemon.cpp
    src/device_hub.cpp
    src/local_machine.cpp
    src/mod_sync.cpp
    src/mcdev_project.cpp
    src/adb.cpp
)
add_library(NetherLink::host_core ALIAS nl_host_core)
netherlink_target_defaults(nl_host_core)
target_include_directories(nl_host_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nl_host_core PUBLIC NetherLink::common NetherLink::proto NetherLink::link NetherLink::json NetherLink::asio)
target_link_libraries(nl_host_core PRIVATE NetherLink::zstd_encoder)
if(WIN32)
    target_link_libraries(nl_host_core PRIVATE iphlpapi)
else()
    target_sources(nl_host_core PRIVATE src/posix_process.cpp)
endif()

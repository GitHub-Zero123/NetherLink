# 开发 NetherLink 本身用的工具，不属于产品。
add_executable(nl_link_console link_console/main.cpp)
netherlink_target_defaults(nl_link_console)
target_link_libraries(nl_link_console PRIVATE NetherLink::host_core)
if(WIN32)
    target_link_libraries(nl_link_console PRIVATE NetherLink::host_ui iphlpapi)
endif()

if(WIN32)
    # 配对窗口演示：显示真实窗口，或离屏导出 PNG。
    add_executable(nl_pairing_window_demo WIN32 pairing_window_demo/main.cpp)
    netherlink_target_defaults(nl_pairing_window_demo)
    target_link_libraries(nl_pairing_window_demo PRIVATE NetherLink::host_ui)
    target_compile_definitions(nl_pairing_window_demo PRIVATE UNICODE _UNICODE)
endif()

# 开发 NetherLink 本身用的工具，不属于产品。
add_executable(nl_link_console link_console/main.cpp)
netherlink_target_defaults(nl_link_console)
target_link_libraries(nl_link_console PRIVATE NetherLink::host_core)

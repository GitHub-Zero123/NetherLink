add_library(nl_proto STATIC
    src/frame.cpp
    src/mux_frame.cpp
    src/jsonrpc.cpp
)
add_library(NetherLink::proto ALIAS nl_proto)
netherlink_target_defaults(nl_proto)
target_include_directories(nl_proto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nl_proto PUBLIC NetherLink::common NetherLink::json)

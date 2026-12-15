add_library(nl_link STATIC
    src/endpoint.cpp
    src/transport_registry.cpp
    src/transport/tcp/tcp_transport.cpp
    src/transport/relay/reserved_relay_transport.cpp
    src/mux_session.cpp
    src/rpc_peer.cpp
    src/rpc_link.cpp
)
add_library(NetherLink::link ALIAS nl_link)
netherlink_target_defaults(nl_link)
target_include_directories(nl_link PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(nl_link PUBLIC NetherLink::common NetherLink::proto NetherLink::json NetherLink::asio)

enable_language(C)
add_library(nl_blake2 STATIC ../../third_party/blake2/blake2s-ref.c)
target_include_directories(nl_blake2 PUBLIC ../../third_party/blake2)

add_library(nl_link STATIC
    src/route_auth.cpp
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
target_link_libraries(nl_link PUBLIC NetherLink::common NetherLink::proto NetherLink::json NetherLink::asio PRIVATE nl_blake2)

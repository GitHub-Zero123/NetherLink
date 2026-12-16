add_library(nl_common STATIC
    src/error.cpp
    src/bytes.cpp
    src/file_tree.cpp
)
add_library(NetherLink::common ALIAS nl_common)
netherlink_target_defaults(nl_common)
target_include_directories(nl_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

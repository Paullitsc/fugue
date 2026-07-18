find_package(asio CONFIG REQUIRED)
find_package(Threads REQUIRED)

add_library(net_proto STATIC
    echo.cpp
    protocol.cpp
    framing.cpp
)

target_include_directories(net_proto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(net_proto PUBLIC asio::asio Threads::Threads crdt)
target_compile_definitions(net_proto PUBLIC ASIO_NO_DEPRECATED)

add_executable(echo_main echo_main.cpp)
target_link_libraries(echo_main PRIVATE net_proto)

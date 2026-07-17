add_library(crdt STATIC
    crdt.cpp
)

target_include_directories(crdt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

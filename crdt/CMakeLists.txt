add_library(crdt STATIC
    types.cpp
    document.cpp
    block_document.cpp
    op_buffer.cpp
    encode.cpp
    anchor.cpp
    storage.cpp
)

target_include_directories(crdt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(crdt PUBLIC cxx_std_23)

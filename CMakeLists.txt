cmake_minimum_required(VERSION 3.25)
project(crdt_edit CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

enable_testing()

add_subdirectory(crdt)
add_subdirectory(editor)
add_subdirectory(net)
add_subdirectory(agent)
add_subdirectory(tests)
add_subdirectory(bench)

find_package(ftxui CONFIG REQUIRED)

add_executable(editor main.cpp)
target_link_libraries(editor PRIVATE ftxui::component)

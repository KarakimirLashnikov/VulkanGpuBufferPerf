cmake_minimum_required(VERSION 3.19)
project(Engine LANGUAGES CXX C)

add_subdirectory(core)
add_subdirectory(vulkan)
add_subdirectory(window)
add_subdirectory(shader)

add_library(Engine INTERFACE)

target_link_libraries(Engine INTERFACE Engine::Core Engine::Vulkan Engine::Window Engine::Shader)
target_include_directories(Engine INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/..)
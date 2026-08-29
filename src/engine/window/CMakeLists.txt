cmake_minimum_required(VERSION 3.19)
project(EngineWindow LANGUAGES CXX C)

# sdl_window.hpp 暴露 VkInstance / VkSurfaceKHR，需要 Vulkan 头文件（不必链接 loader）
find_package(Vulkan REQUIRED)

include(FetchContent)
FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-3.4.14
)
# 构建类型
set(SDL_SHARED OFF CACHE BOOL "Build SDL3 as shared library" FORCE)
set(SDL_STATIC ON  CACHE BOOL "Build SDL3 as static library" FORCE)
# 关闭测试和示例
set(SDL_TEST_LIBRARY OFF CACHE BOOL "Build the SDL3_test library" FORCE)  # 关闭测试库
set(SDL_TESTS         OFF CACHE BOOL "Build the test directory" FORCE)    # 关闭测试目录
set(SDL_EXAMPLES      OFF CACHE BOOL "Build the examples directory" FORCE) # 关闭示例
# 关闭不需要的子系统
set(SDL_AUDIO    OFF CACHE BOOL "Enable Audio subsystem" FORCE)
set(SDL_GPU      OFF CACHE BOOL "Enable GPU subsystem" FORCE)
set(SDL_RENDER   OFF CACHE BOOL "Enable Render subsystem" FORCE)
set(SDL_CAMERA   OFF CACHE BOOL "Enable Camera subsystem" FORCE)
set(SDL_TRAY     OFF CACHE BOOL "Enable Tray subsystem" FORCE)
set(SDL_DIALOG   OFF CACHE BOOL "Enable Dialog subsystem" FORCE)   # 不需要文件对话框
# 保留必要子系统
set(SDL_VIDEO    ON  CACHE BOOL "Enable Video subsystem" FORCE)    # 窗口 + Vulkan 表面
# 输入设备（按需）
set(SDL_JOYSTICK ON  CACHE BOOL "Enable Joystick subsystem" FORCE)
set(SDL_HAPTIC   OFF CACHE BOOL "Enable Haptic subsystem" FORCE)   # 力反馈，一般不需要
set(SDL_SENSOR   OFF CACHE BOOL "Enable Sensor subsystem" FORCE)   # 传感器，移动端可能需要
# 依赖库链接方式
set(SDL_DEPS_SHARED ON CACHE BOOL "Load dependencies dynamically" FORCE)
FetchContent_MakeAvailable(SDL3)

add_library(EngineWindow STATIC sdl_window.cpp)
add_library(Engine::Window ALIAS EngineWindow)

target_include_directories(EngineWindow PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../core   # log.hpp（EngineCore 的 include 目录是 PRIVATE，不继承）
)

target_link_libraries(EngineWindow
    PUBLIC
        SDL3::SDL3-static
        Vulkan::Headers
    PRIVATE
        Engine::Core
)
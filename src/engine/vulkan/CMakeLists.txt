cmake_minimum_required(VERSION 3.19)
project(EngineVulkan LANGUAGES CXX C)

find_package(Vulkan REQUIRED)

# 1. VolK - Vulkan 加载器
include(FetchContent)
FetchContent_Declare(
    volk
    GIT_REPOSITORY https://github.com/zeux/volk.git
    GIT_TAG        master
)
FetchContent_MakeAvailable(volk)

FetchContent_Declare(
    vma
    GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG        v3.1.0
)
FetchContent_MakeAvailable(vma)

# 3. shaderc - 着色器编译（从源码构建，需确保网络畅通）
# shaderc v2026.x 已不再使用 git 子模块，第三方依赖需按 DEPS 指定版本自行提供。
# 这里预先用 FetchContent 拉取 glslang / SPIRV-Tools / SPIRV-Headers，
# shaderc 检测到这些 target 已存在便会跳过 add_subdirectory，避免 FATAL 报错。
# 正确选项为 SHADERC_SKIP_TESTS / SHADERC_SKIP_EXAMPLES
set(SHADERC_SKIP_TESTS     ON  CACHE BOOL "Skip building tests" FORCE)
set(SHADERC_SKIP_EXAMPLES  ON  CACHE BOOL "Skip building examples" FORCE)
# SPIRV-Tools 也不构建测试（避免拉取 effcee/re2/abseil-cpp）
set(SPIRV_SKIP_TESTS       ON  CACHE BOOL "Skip building SPIRV-Tools tests" FORCE)
set(SPIRV_BUILD_TESTS      OFF CACHE BOOL "Build SPIRV-Tools tests" FORCE)
# glslang：保持 shaderc 需要的 HLSL 支持，不构建测试
set(GLSLANG_TESTS          OFF CACHE BOOL "Build glslang tests" FORCE)
set(ENABLE_HLSL            ON  CACHE BOOL "Enable HLSL support" FORCE)
# 关键：shaderc 默认强制静态 CRT（/MTd），而单独 FetchContent 的
# SPIRV-Tools/glslang 使用 MSVC 默认动态 CRT（/MDd），链接 shaderc_shared
# 时会报 LNK2038 RuntimeLibrary 不匹配。统一为动态 CRT。
set(SHADERC_ENABLE_SHARED_CRT ON CACHE BOOL "Use the shared CRT instead of the static CRT" FORCE)

FetchContent_Declare(
    spirv-headers
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git
    GIT_TAG        29981f65241605e08b0ede4cfeb999fe3b723c6a  # shaderc v2026.3 DEPS 指定版本
)
FetchContent_Declare(
    spirv-tools
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Tools.git
    GIT_TAG        b707790a898e44038547df54580022fc1cf89c3d  # shaderc v2026.3 DEPS 指定版本
)
FetchContent_Declare(
    glslang
    GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
    GIT_TAG        168d452a4f460d24b588fed08477a81c44ee27a1  # shaderc v2026.3 DEPS 指定版本
)

# 按依赖顺序：SPIRV-Headers -> SPIRV-Tools -> glslang -> shaderc
FetchContent_MakeAvailable(spirv-headers)
FetchContent_MakeAvailable(spirv-tools)
FetchContent_MakeAvailable(glslang)

FetchContent_Declare(
    shaderc
    GIT_REPOSITORY https://github.com/google/shaderc.git
    GIT_TAG        v2026.3  # 使用与 Vulkan 兼容的稳定标签
)
FetchContent_MakeAvailable(shaderc)

add_library(EngineVulkan STATIC impl/vk1_1.cpp
    vulkan_context.cpp
    device_selector.cpp
    vma_impl.cpp)
add_library(Engine::Vulkan ALIAS EngineVulkan)

target_include_directories(
    EngineVulkan PRIVATE 
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(
    EngineVulkan PUBLIC 
    Vulkan::Headers
    volk
    GPUOpen::VulkanMemoryAllocator
    shaderc
    PRIVATE 
    Engine::Core
    Engine::Window
)


# ---------- 编译定义 ----------
# 平台宏必须按平台条件定义而非展开为 0：vulkan.h 用 #ifdef VK_USE_PLATFORM_*_KHR 判断，
# 定义成 =0 仍会被视为"已定义"（Android 上会错误 include <windows.h>）。
if(WIN32)
    target_compile_definitions(EngineVulkan PUBLIC VK_USE_PLATFORM_WIN32_KHR=1)
elseif(ANDROID)
    target_compile_definitions(EngineVulkan PUBLIC VK_USE_PLATFORM_ANDROID_KHR=1)
endif()
# 走动态函数（由 volk 提供），避免引用 vulkan-1.lib 的全局符号
target_compile_definitions(EngineVulkan PUBLIC 
    VULKAN_HPP_NO_EXCEPTIONS
    VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1
    VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0   # 禁用 hpp 自带的 DynamicLoader
    VMA_STATIC_VULKAN_FUNCTIONS=0
    VMA_DYNAMIC_VULKAN_FUNCTIONS=1
)


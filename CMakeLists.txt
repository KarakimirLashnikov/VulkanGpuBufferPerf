cmake_minimum_required(VERSION 3.19)
project(VkGpuBufferPerf VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8)
endif()


set(SOURCES
    src/main.cpp
)

if(ANDROID)
    # APK 打包需要 shared library：native_app_glue.c 导出 ANativeActivity_onCreate，
    # Activity 框架加载 libvulkan_gpu_buffer_perf.so 后经它驱动 android_main。
    add_library(vulkan_gpu_buffer_perf SHARED ${SOURCES})
    # Android 15/16KB page-size devices require every ELF LOAD segment to be
    # aligned to 16KB. NDK 26's default linker page size is 4KB, so make the
    # requirement explicit for the native library (ZIP alignment alone is not
    # sufficient; the loader validates the ELF program headers themselves).
    target_link_options(vulkan_gpu_buffer_perf PRIVATE
        "-Wl,-z,max-page-size=16384"
        "-Wl,-z,common-page-size=16384"
    )
else()
    add_executable(vulkan_gpu_buffer_perf ${SOURCES})
endif()

add_subdirectory(src/engine)

target_link_libraries(
    vulkan_gpu_buffer_perf PRIVATE 
    Engine
)

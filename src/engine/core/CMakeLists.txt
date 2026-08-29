cmake_minimum_required(VERSION 3.19)
project(EngineCore LANGUAGES CXX C)

# 关闭所有非必要构建项，加快编译
set(SPDLOG_BUILD_ALL         OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_SHARED      OFF CACHE BOOL "" FORCE)  # 静态库
set(SPDLOG_ENABLE_PCH        OFF CACHE BOOL "" FORCE)  # 不用预编译头
set(SPDLOG_BUILD_EXAMPLE     OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE_HO  OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS       OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS_HO    OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH       OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_WARNINGS    OFF CACHE BOOL "" FORCE)  # 保持项目原有警告设置

set(SPDLOG_BUILD_PIC         ON  CACHE BOOL "" FORCE)  # 关键：Android 需要 -fPIC

include(FetchContent)
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.17.0
)
FetchContent_MakeAvailable(spdlog)

# FetchContent_Declare(
#     boost_headers
#     URL https://archives.boost.io/release/1.92.0/source/boost_1_92_0.tar.gz
#     DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# )
# FetchContent_GetProperties(boost_headers)
# if (NOT boost_headers_POPULATED)
#     FetchContent_Populate(boost_headers)
# endif ()

add_library(
    EngineCore STATIC
    log.cpp
    csv_writer.cpp
)

add_library(Engine::Core ALIAS EngineCore)

target_include_directories(EngineCore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(EngineCore PUBLIC spdlog::spdlog)
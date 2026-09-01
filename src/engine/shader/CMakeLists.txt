cmake_minimum_required(VERSION 3.19)
project(EngineShader LANGUAGES CXX C)

set(SPIRV_REFLECT_EXECUTABLE OFF CACHE BOOL "" FORCE)
set(SPIRV_REFLECT_STATIC_LIB ON CACHE BOOL "" FORCE)
set(SPIRV_REFLECT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPIRV_REFLECT_ENABLE_ASSERTS OFF CACHE BOOL "" FORCE)
set(SPIRV_REFLECT_ENABLE_ASAN OFF CACHE BOOL "" FORCE)

include(FetchContent)
FetchContent_Declare(
    spirv-reflect
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Reflect.git
    GIT_TAG        vulkan-sdk-1.4.313.0
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(spirv-reflect)

# MakeAvailable 之后必须自己补的几件事
if(TARGET spirv-reflect-static)
    add_library(SPIRVReflect::SPIRVReflect ALIAS spirv-reflect-static)

    set_target_properties(spirv-reflect-static PROPERTIES POSITION_INDEPENDENT_CODE ON)

    target_compile_definitions(spirv-reflect-static PUBLIC SPIRV_REFLECT_DISABLE_CPP_BINDINGS)

    if(MSVC)
        target_compile_definitions(spirv-reflect-static PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()

add_library(EngineShader STATIC)
add_library(Engine::Shader ALIAS EngineShader)

target_link_libraries(
    EngineShader 
    PUBLIC 
    SPIRVReflect::SPIRVReflect
    PRIVATE 
    Engine::Core
)

target_include_directories(EngineShader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/..)
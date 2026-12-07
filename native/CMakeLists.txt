cmake_minimum_required(VERSION 3.25)
project(Xbox360RunnerNative LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(x360core SHARED
    src/aes128.cpp
    src/xex2_loader.cpp
    src/guest_memory.cpp
    src/xenon_cpu.cpp
    src/xenon_jit.cpp
    src/xenon_kernel.cpp
    src/xenon_path_resolver.cpp
    src/xenon_file_handle.cpp
    src/xenon_vfs.cpp
    src/xenon_device_control.cpp
    src/xenon_re_lab.cpp
    src/xenos_gpu.cpp
    src/x360_api.cpp
)

target_include_directories(x360core PUBLIC include)
target_compile_definitions(x360core PRIVATE X360CORE_EXPORTS)
set_target_properties(x360core PROPERTIES PREFIX "")

if(MSVC)
    target_compile_options(x360core PRIVATE /W4 /utf-8)
else()
    target_compile_options(x360core PRIVATE -O3 -march=native -Wall -Wextra)
    if(WIN32)
        target_link_options(x360core PRIVATE -static)
        target_link_libraries(x360core PRIVATE winmm)
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(x360_vfs_tests
        tests/vfs_tests.cpp
        src/aes128.cpp
        src/xex2_loader.cpp
        src/guest_memory.cpp
        src/xenon_cpu.cpp
        src/xenon_jit.cpp
        src/xenon_kernel.cpp
        src/xenon_path_resolver.cpp
        src/xenon_file_handle.cpp
        src/xenon_vfs.cpp
        src/xenon_device_control.cpp
        src/xenon_re_lab.cpp
        src/xenos_gpu.cpp
    )
    target_include_directories(x360_vfs_tests PRIVATE include)
    if(NOT MSVC AND WIN32)
        target_link_options(x360_vfs_tests PRIVATE -static)
        target_link_libraries(x360_vfs_tests PRIVATE winmm)
    endif()
    add_test(NAME x360_vfs_tests COMMAND x360_vfs_tests)
endif()

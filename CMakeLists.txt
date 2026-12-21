cmake_minimum_required(VERSION 3.18)
project(tumblebugs_recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

add_library(tb_runtime STATIC
    runtime/common/guest_arena.cpp
    runtime/common/msvc_eh.cpp
    runtime/common/vfs_win32.cpp
    runtime/common/win32_common.cpp
    runtime/tb/audiow32_shim.cpp
    runtime/tb/expat_shim.cpp
    runtime/tb/gl1_shim.cpp
    runtime/tb/host_shim.cpp
    runtime/tb/registry_shim.cpp
)
target_include_directories(tb_runtime PUBLIC runtime/common runtime/tb third_party)
target_link_libraries(tb_runtime PUBLIC Threads::Threads m dl)

add_executable(runtime_unit_tests tests/runtime_unit_tests.cpp)
target_link_libraries(runtime_unit_tests PRIVATE tb_runtime)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/recomp_dispatch.c")
    file(GLOB RECOMP_TU_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/generated/recomp_[0-9][0-9].c")
    list(SORT RECOMP_TU_SRCS)

    add_library(tb_lifted STATIC
        ${RECOMP_TU_SRCS}
        generated/recomp_dispatch.c
        generated/recomp_imports.c
        generated/tb_pe_image.c
    )
    target_include_directories(tb_lifted PUBLIC runtime/common generated)
    target_compile_options(tb_lifted PRIVATE -O2 -Wno-unused-label -Wno-unused-variable -Wno-parentheses)

    add_executable(tb_host_test
        tests/tb_host_test.cpp
        runtime/tb/tb_bootstrap.cpp
    )
    target_include_directories(tb_host_test PRIVATE runtime/common runtime/tb generated)
    target_link_libraries(tb_host_test PRIVATE tb_lifted tb_runtime)
endif()

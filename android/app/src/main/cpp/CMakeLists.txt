cmake_minimum_required(VERSION 3.18)
project(tumblebugs_android C CXX)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../..")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

add_compile_definitions(TB_ANDROID_APP=1)
set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,-z,max-page-size=16384")

file(GLOB TB_GEN_SRCS "${REPO_ROOT}/generated/recomp_[0-9][0-9].c")
list(SORT TB_GEN_SRCS)

add_library(tb_gen STATIC
    ${TB_GEN_SRCS}
    "${REPO_ROOT}/generated/recomp_dispatch.c"
    "${REPO_ROOT}/generated/recomp_imports.c"
    "${REPO_ROOT}/generated/tb_pe_image.c"
)
target_include_directories(tb_gen PRIVATE
    "${REPO_ROOT}/runtime/common"
    "${REPO_ROOT}/generated"
)
target_compile_options(tb_gen PRIVATE -O2 -Wno-unused-label -Wno-unused-function -Wno-unused-variable -Wno-parentheses)

add_library(tb_common STATIC
    "${REPO_ROOT}/runtime/common/guest_arena.cpp"
    "${REPO_ROOT}/runtime/common/msvc_eh.cpp"
    "${REPO_ROOT}/runtime/common/vfs_win32.cpp"
    "${REPO_ROOT}/runtime/common/win32_common.cpp"
    "${REPO_ROOT}/runtime/tb/audiow32_shim.cpp"
    "${REPO_ROOT}/runtime/tb/expat_shim.cpp"
    "${REPO_ROOT}/runtime/tb/gl1_shim.cpp"
    "${REPO_ROOT}/runtime/tb/host_shim.cpp"
    "${REPO_ROOT}/runtime/tb/registry_shim.cpp"
)
target_include_directories(tb_common PUBLIC
    "${REPO_ROOT}/runtime/common"
    "${REPO_ROOT}/runtime/tb"
    "${REPO_ROOT}/third_party"
)
target_link_libraries(tb_common PUBLIC android log m dl OpenSLES)

add_library(tumblebugs SHARED
    "${REPO_ROOT}/runtime/tb/tb_bootstrap.cpp"
    "${REPO_ROOT}/runtime/tb/tb_android_jni.cpp"
)
target_include_directories(tumblebugs PRIVATE
    "${REPO_ROOT}/runtime/common"
    "${REPO_ROOT}/runtime/tb"
    "${REPO_ROOT}/generated"
)
# Link tb_gen BEFORE tb_common so strong recomp_dispatch overrides weak fallback
target_link_libraries(tumblebugs PRIVATE tb_gen tb_common GLESv2 EGL android log)
